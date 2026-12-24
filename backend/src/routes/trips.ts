import { Router, Request, Response } from "express";
import { getFirestore } from "firebase-admin/firestore";
import "../firebase.ts";
import { mqttClient } from "../index.ts";
import { getStorage } from "firebase-admin/storage";
import { spawn } from "child_process";
import fs from "fs";
import path from "path";
import os from "os";

const router = Router();
const db = getFirestore();

// Helper: delete all audioBroadcasts for a busId (Firestore + Storage) + MQTT CLEAR_ALL
async function clearAllAudioBroadcastsForBus(busId: string) {
  const snap = await db.collection("audioBroadcasts").where("busId", "==", busId).get();
  if (snap.empty) return 0;

  const batch = db.batch();
  const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");

  for (const doc of snap.docs) {
    const storagePath = doc.data()?.storagePath;
    if (storagePath) {
      await bucket.file(storagePath).delete().catch(() => {});
    }
    batch.delete(doc.ref);
  }
  await batch.commit();

  mqttClient.publish(`smartbus/${busId}/audio`, JSON.stringify({ action: "CLEAR_ALL" }));
  return snap.size;
}

// Helper: compact Bangladesh time label for 128x64 OLED (e.g. "2:36A", "11:05P")
function makeTimeLabel(d: Date): string {
  const bd = new Date(d.getTime() + 6 * 60 * 60 * 1000);
  const hh = bd.getUTCHours();
  const mm = String(bd.getUTCMinutes()).padStart(2, '0');
  const ampm = hh >= 12 ? 'P' : 'A';
  const h12 = hh % 12 || 12;
  return `${h12}:${mm}${ampm}`;
}

// Helper: BD phone validation. Accepts 01XXXXXXXXX (11 digits) or +8801XXXXXXXXX (13 chars).
// Returns normalized form (01XXXXXXXXX) or "" if invalid.
function normalizeBdPhone(raw: any): string {
  if (raw === undefined || raw === null) return "";
  const s = String(raw).trim();
  if (!s) return "";
  if (!/^\+?[0-9]+$/.test(s)) return "";
  let digits = s.startsWith("+880") ? "0" + s.slice(4) : s.startsWith("880") ? "0" + s.slice(3) : s;
  if (!/^01[0-9]{9}$/.test(digits)) return "";
  return digits;
}

// ==========================================
// 1. Fleet Setup (Driver & Helper)
// ==========================================
router.post("/setup", async (req: Request, res: Response) => {
  try {
    const {
      busId, busName, route, driverName, driverPhone, helperName, helperPhone,
      emergencyContacts, simNumber, emergencySmsText, notifyBySms, notifyByCall
    } = req.body;

    if (!busId) {
      res.status(400).json({ error: "Missing busId" });
      return;
    }

    // Validate SIM number if provided (empty allowed).
    let simNorm = "";
    if (simNumber !== undefined && String(simNumber).trim() !== "") {
      simNorm = normalizeBdPhone(simNumber);
      if (!simNorm) {
        res.status(400).json({ error: "Invalid SIM number (use 01XXXXXXXXX or +8801XXXXXXXXX)" });
        return;
      }
    }

    // Validate emergencyContacts (all non-empty items must be valid BD numbers).
    let contactsNorm: string[] = [];
    if (emergencyContacts !== undefined) {
      if (!Array.isArray(emergencyContacts)) {
        res.status(400).json({ error: "emergencyContacts must be an array" });
        return;
      }
      for (const c of emergencyContacts) {
        if (String(c).trim() === "") continue;
        const n = normalizeBdPhone(c);
        if (!n) {
          res.status(400).json({ error: `Invalid emergency contact: ${c}` });
          return;
        }
        contactsNorm.push(n);
      }
    }

    // Validate SMS text (max 80 chars, empty allowed).
    let smsText = "";
    if (emergencySmsText !== undefined && emergencySmsText !== null) {
      smsText = String(emergencySmsText).trim();
      if (smsText.length > 80) {
        res.status(400).json({ error: "emergencySmsText must be ≤ 80 characters" });
        return;
      }
    }

    const smsFlag = notifyBySms === undefined ? true : !!notifyBySms;
    const callFlag = notifyByCall === undefined ? true : !!notifyByCall;

    await db.collection("buses").doc(busId).set({
      busId,
      busName: busName || "",
      route: route || "",
      driverName: driverName || "",
      driverPhone: driverPhone || "",
      helperName: helperName || "",
      helperPhone: helperPhone || "",
      emergencyContacts: contactsNorm,
      simNumber: simNorm,
      emergencySmsText: smsText,
      notifyBySms: smsFlag,
      notifyByCall: callFlag,
      updatedAt: new Date().toISOString()
    }, { merge: true });

    // Publish extended contacts payload (backward compatible: still has numbers)
    const topic = `smartbus/${busId}/contacts`;
    const payload = JSON.stringify({
      numbers: contactsNorm,
      notifyBySms: smsFlag,
      notifyByCall: callFlag,
      emergencySmsText: smsText,
      simNumber: simNorm
    });
    mqttClient.publish(topic, payload);

    res.json({ message: "Fleet setup saved successfully" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 2. Get Fleet Setup for a single bus
// ==========================================
router.get("/setup/:busId", async (req: Request, res: Response) => {
  try {
    const busId = req.params.busId as string;
    const doc = await db.collection("buses").doc(busId).get();
    if (!doc.exists) {
      res.json({ message: "Bus not configured yet" });
      return;
    }
    res.json(doc.data());
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 2B. Get emergency config (for ESP32 OLED BUS INFO SIM number)
// ==========================================
router.get("/config/:busId", async (req: Request, res: Response) => {
  try {
    const busId = req.params.busId as string;
    const doc = await db.collection("buses").doc(busId).get();
    if (!doc.exists) {
      res.json({ simNumber: "", notifyBySms: true, notifyByCall: true, emergencySmsText: "" });
      return;
    }
    const d = doc.data() as any;
    res.json({
      simNumber: d?.simNumber || "",
      notifyBySms: d?.notifyBySms !== false,
      notifyByCall: d?.notifyByCall !== false,
      emergencySmsText: d?.emergencySmsText || ""
    });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 3. Get ALL Buses
// ==========================================
router.get("/buses", async (req: Request, res: Response) => {
  try {
    const snapshot = await db.collection("buses").get();
    const buses = snapshot.docs.map(doc => ({ id: doc.id, ...doc.data() }));
    res.json(buses);
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 4. Start a Trip
// ==========================================
router.post("/start", async (req: Request, res: Response) => {
  try {
    const { busId, operatorUid } = req.body;
    const activeTrips = await db.collection("trips").where("busId", "==", busId).where("status", "==", "IN_PROGRESS").get();

    if (!activeTrips.empty) {
       res.status(400).json({ error: "A trip is already active for this bus." });
       return;
    }

    const now = new Date();
    const bdTime = new Date(now.getTime() + (6 * 60 * 60 * 1000));
    
    const day = String(bdTime.getUTCDate()).padStart(2, '0');
    const month = String(bdTime.getUTCMonth() + 1).padStart(2, '0');
    const year = bdTime.getUTCFullYear();
    const hours = String(bdTime.getUTCHours()).padStart(2, '0');
    const minutes = String(bdTime.getUTCMinutes()).padStart(2, '0');
    
    const tripId = `TRIP-${day}-${month}-${year}-${hours}${minutes}`;

    const tripData = {
      busId,
      operatorUid: operatorUid || "unknown",
      status: "IN_PROGRESS",
      startedAt: now.toISOString(),
    };

    await db.collection("trips").doc(tripId).set(tripData);
    res.status(201).json({ message: "Trip started", tripId: tripId });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 5. End a Trip (also clears GPS trail + audio broadcasts)
// ==========================================
router.post("/end", async (req: Request, res: Response) => {
  try {
    const { busId } = req.body;
    const activeTrips = await db.collection("trips").where("busId", "==", busId).where("status", "==", "IN_PROGRESS").get();

    if (activeTrips.empty) {
       res.status(400).json({ error: "No active trip found for this bus." });
       return;
    }

    const tripDoc = activeTrips.docs[0]!;
    await tripDoc.ref.update({
      status: "COMPLETED",
      endedAt: new Date().toISOString(),
    });

    const historySnapshot = await db.collection("gpsHistory").where("busId", "==", busId).get();
    if (!historySnapshot.empty) {
      const batch = db.batch();
      historySnapshot.docs.forEach((doc) => { 
        batch.delete(doc.ref); 
      });
      await batch.commit();
      console.log(`[CLEANUP] Deleted ${historySnapshot.size} GPS points for ${busId}`);
    }

    const clearedAudio = await clearAllAudioBroadcastsForBus(busId);
    if (clearedAudio > 0) {
      console.log(`[CLEANUP] Deleted ${clearedAudio} audio broadcast(s) for ${busId}`);
    }

    res.status(200).json({ message: "Trip ended, GPS trail and voice broadcasts cleared" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 6. Record Attendance (BOARDING / EXIT / ALREADY_SCANNED)
//    Backend is authoritative:
//    - no active trip -> 400 (no doc)
//    - no previous scan for this uid in this trip -> BOARDING
//    - last BOARDING <60s -> alreadyScanned (no doc)
//    - last BOARDING >=60s -> EXIT
//    - last EXIT <60s -> alreadyScanned (no doc)
//    - last EXIT >=60s -> BOARDING (re-board)
// ==========================================
const ATTENDANCE_COOLDOWN_MS = 60 * 1000;

router.post("/attendance", async (req: Request, res: Response) => {
  try {
    const { uid, type, busId, studentName } = req.body;

    if (!uid || !busId) {
      res.status(400).json({ error: "Missing uid or busId" });
      return;
    }

    const activeTrips = await db.collection("trips")
      .where("busId", "==", busId)
      .where("status", "==", "IN_PROGRESS")
      .get();

    if (activeTrips.empty) {
      res.status(400).json({ error: "No active trip. Ignoring scan." });
      return;
    }

    const tripId = activeTrips.docs[0]!.id;

    // Resolve student name from users.rfidUid (same as before)
    let finalName = studentName || "Unknown";
    const studentQuery = await db.collection("users").where("rfidUid", "==", uid).get();
    if (!studentQuery.empty) {
      finalName = studentQuery.docs[0].data().displayName || "Unknown";
    } else if (studentName) {
      finalName = studentName;
    }

    // Latest attendance doc for this uid in this trip
    const prevSnap = await db.collection("tripAttendance")
      .where("busId", "==", busId)
      .where("tripId", "==", tripId)
      .where("uid", "==", uid)
      .get();

    let lastType = "";
    let lastTsMs = 0;
    if (!prevSnap.empty) {
      let latestDoc: any = null;
      let latestMs = 0;
      for (const d of prevSnap.docs) {
        const data: any = d.data();
        const ms = new Date(data.timestamp).getTime();
        if (ms > latestMs) { latestMs = ms; latestDoc = data; }
      }
      if (latestDoc) {
        lastType = latestDoc.type || "";
        lastTsMs = latestMs;
      }
    }

    const now = Date.now();
    const withinCooldown = (lastTsMs > 0) && (now - lastTsMs < ATTENDANCE_COOLDOWN_MS);

    let resolvedType = "";
    if (lastType === "") {
      resolvedType = "BOARDING";
    } else if (lastType === "BOARDING") {
      if (withinCooldown) {
        res.status(200).json({
          message: "Already scanned",
          studentName: finalName,
          type: "",
          alreadyScanned: true
        });
        return;
      }
      resolvedType = "EXIT";
    } else if (lastType === "EXIT") {
      if (withinCooldown) {
        res.status(200).json({
          message: "Already scanned",
          studentName: finalName,
          type: "",
          alreadyScanned: true
        });
        return;
      }
      resolvedType = "BOARDING";
    } else {
      // Unknown last type -> treat as fresh boarding
      resolvedType = "BOARDING";
    }

    const eventData = {
      uid,
      type: resolvedType,
      busId,
      tripId,
      studentName: finalName,
      timestamp: new Date(now).toISOString(),
    };

    const docRef = await db.collection("tripAttendance").add(eventData);

    res.status(201).json({
      message: "Attendance recorded",
      eventId: docRef.id,
      studentName: finalName,
      type: resolvedType,
      alreadyScanned: false
    });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 7. GPS Endpoint
// ==========================================
router.post("/gps", async (req: Request, res: Response) => {
  try {
    const { busId, lat, lng, speed, status, ip } = req.body;
    await db.collection("buses").doc(busId).set({
      busId: busId,
      lastIp: ip || "Unknown",
      lastIpUpdatedAt: new Date().toISOString(),
      lastLocation: {
        lat: Number(lat),
        lng: Number(lng),
        speed: Number(speed || 0),
        status: status || "Moving",
        updatedAt: new Date().toISOString()
      }
    }, { merge: true });

    await db.collection("gpsHistory").add({
      busId,
      lat: Number(lat),
      lng: Number(lng),
      timestamp: new Date().toISOString()
    });

    res.status(200).json({ message: "GPS location updated" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 8. Trigger Emergency
// ==========================================
router.post("/emergency", async (req: Request, res: Response) => {
  try {
    const { busId, lat, lng } = req.body;
    const emergencyData = {
      busId, lat: lat || 0, lng: lng || 0, status: "ACTIVE",
      timestamp: new Date().toISOString(), cellularNotification: "not_configured" 
    };
    const docRef = await db.collection("emergencyEvents").add(emergencyData);
    res.status(201).json({ message: "Emergency recorded", eventId: docRef.id });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 9. Get Active Emergencies
// ==========================================
router.get("/emergency", async (req: Request, res: Response) => {
  try {
    const snapshot = await db.collection("emergencyEvents").where("status", "==", "ACTIVE").orderBy("timestamp", "desc").get();
    const events = snapshot.docs.map(doc => ({ id: doc.id, ...doc.data() }));
    res.json(events);
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 10. Resolve Emergency
// ==========================================
router.post("/emergency/:id/resolve", async (req: Request, res: Response) => {
  try {
    const { id } = req.params;
    await db.collection("emergencyEvents").doc(id).update({
      status: "RESOLVED", resolvedAt: new Date().toISOString()
    });
    res.json({ message: "Emergency resolved" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 11. Student Request
// ==========================================
router.post("/request", async (req: Request, res: Response) => {
  try {
    const { busId, message, studentName, lat, lng, studentUid } = req.body;
    
    if (!message || message.length > 35) { 
       res.status(400).json({ error: "Message too long for bus display" });
       return;
    }

    const requestData: any = { 
      busId, 
      message, 
      studentName: studentName || "Unknown Student",
      studentUid: studentUid || "unknown",
      status: "PENDING", 
      timestamp: new Date().toISOString() 
    };

    if (lat !== undefined && lng !== undefined) {
      requestData.lat = Number(lat);
      requestData.lng = Number(lng);
    }
    
    await db.collection("busRequests").add(requestData);

    const topic = `smartbus/${busId}/request`;
    mqttClient.publish(topic, JSON.stringify({ message: message }));

    res.status(201).json({ message: "Request sent to bus" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 12. ESP32 Fetches Pending Requests
// ==========================================
router.get("/request/:busId", async (req: Request, res: Response) => {
  try {
    const busId = req.params.busId as string;
    const snapshot = await db.collection("busRequests").where("busId", "==", busId).where("status", "==", "PENDING").get();
      
    if (snapshot.empty) {
      res.json({ hasRequest: false });
      return;
    }

    const requestDoc = snapshot.docs[0]!;
    const requestData = requestDoc.data();
    await requestDoc.ref.update({ status: "DELIVERED" });

    res.json({ hasRequest: true, message: requestData.message });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 13. Admin Requests Photo
// ==========================================
router.post("/photo/request", async (req: Request, res: Response) => {
  try {
    const { busId } = req.body;
    const requestData = {
      busId, status: "PENDING", timestamp: new Date().toISOString()
    };
    const docRef = await db.collection("capturePhotoRequests").add(requestData);

    const topic = `smartbus/${busId}/camera`;
    mqttClient.publish(topic, JSON.stringify({ requestId: docRef.id, action: "CAPTURE" }));

    res.status(201).json({ message: "Camera trigger sent", requestId: docRef.id });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 14. ESP32 Uploads Photo
// ==========================================
router.post("/photo/upload", async (req: Request, res: Response) => {
  try {
    const { requestId, imageBase64 } = req.body;
    const base64Data = imageBase64.replace(/^data:image\/jpeg;base64,/, "");
    const buffer = Buffer.from(base64Data, "base64");
    const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
    const file = bucket.file(`photos/${requestId}.jpg`);
    
    await file.save(buffer, { metadata: { contentType: "image/jpeg" } });

    await db.collection("capturePhotoRequests").doc(requestId).update({
      status: "STORED", uploadedAt: new Date().toISOString()
    });

    res.status(200).json({ message: "Photo saved to storage" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 15. Admin Sends Voice Message (Broadcast)
// ==========================================
router.post("/audio/send", async (req: Request, res: Response) => {
  try {
    const { busId, audioBase64, durationSec } = req.body;
    if (!busId || !audioBase64) {
      res.status(400).json({ error: "Missing busId or audioBase64" });
      return;
    }

    const base64Data = audioBase64.replace(/^data:audio\/webm;base64,/, "");
    const buffer = Buffer.from(base64Data, "base64");
    const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
    const fileName = `audio/${busId}-${Date.now()}.webm`;
    const file = bucket.file(fileName);
    
    await file.save(buffer, { metadata: { contentType: "audio/webm" } });

    const now = new Date();
    const dur = Number(durationSec) || 0;
    const timeLabel = makeTimeLabel(now);
    const expiresAt = new Date(now.getTime() + 2 * 60 * 60 * 1000).toISOString();
    const docRef = await db.collection("audioBroadcasts").add({
      busId,
      storagePath: fileName,
      durationSec: dur,
      timeLabel,
      createdAt: now.toISOString(),
      expiresAt,
      status: "READY"
    });

    const topic = `smartbus/${busId}/audio`;
    mqttClient.publish(topic, JSON.stringify({
      action: "PLAY_AUDIO",
      id: docRef.id,
      url: fileName,
      durationSec: String(dur),
      timeLabel
    }));

    res.status(200).json({ message: "Audio sent to bus", broadcastId: docRef.id });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 16. Bus Uploads Audio to Admin (OLD - base64 WAV)
// ==========================================
router.post("/audio/upload", async (req: Request, res: Response) => {
  try {
    const { busId, audioBase64 } = req.body;
    const base64Data = audioBase64.replace(/^data:audio\/wav;base64,/, "");
    const buffer = Buffer.from(base64Data, "base64");
    const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
    const fileName = `bus-audio/${busId}-${Date.now()}.wav`;
    const file = bucket.file(fileName);
    
    await file.save(buffer, { metadata: { contentType: "audio/wav" } });
    await db.collection("busVoiceInbox").add({
      busId, fileName, uploadedAt: new Date().toISOString(),
    });

    res.status(200).json({ message: "Audio uploaded to admin" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 17. Delete a single photo
// ==========================================
router.delete("/photo/:requestId", async (req: Request, res: Response) => {
  try {
    const { requestId } = req.params;
    const docRef = db.collection("capturePhotoRequests").doc(requestId);
    const doc = await docRef.get();
    if (!doc.exists) {
      res.status(404).json({ error: "Photo not found" });
      return;
    }
    await docRef.delete();
    const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
    const file = bucket.file(`photos/${requestId}.jpg`);
    await file.delete().catch(() => {
      console.log(`[STORAGE] Photo ${requestId}.jpg already gone.`);
    });
    res.status(200).json({ message: "Photo deleted successfully" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 18. Admin Requests Voice Recording from Bus
// ==========================================
router.post("/voice/request", async (req: Request, res: Response) => {
  try {
    const { busId } = req.body;
    if (!busId) {
      res.status(400).json({ error: "Missing busId" });
      return;
    }

    const requestData = {
      busId,
      status: "PENDING",
      requestedAt: new Date().toISOString(),
    };
    const docRef = await db.collection("voiceRequests").add(requestData);

    const topic = `smartbus/${busId}/audio`;
    mqttClient.publish(topic, JSON.stringify({
      action: "RECORD",
      requestId: docRef.id
    }));

    console.log(`[VOICE] Recording request sent to ${busId} (requestId: ${docRef.id})`);
    res.status(201).json({ message: "Recording request sent to bus", requestId: docRef.id });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 19. ESP32 Uploads Raw PCM, Backend Converts to MP3
// ==========================================
router.post("/voice/upload", async (req: Request, res: Response) => {
  const tempPcmPath = path.join(os.tmpdir(), `pcm_${Date.now()}.pcm`);
  const tempMp3Path = path.join(os.tmpdir(), `mp3_${Date.now()}.mp3`);

  try {
    const { busId, sampleRate } = req.query;
    if (!busId) {
      res.status(400).json({ error: "Missing busId" });
      return;
    }

    fs.writeFileSync(tempPcmPath, req.body);
    console.log(`[VOICE] Received ${req.body.length} bytes from ${busId}`);

    const ffmpegPath = "ffmpeg";
    const ffmpegArgs = [
      "-hide_banner",
      "-loglevel", "error",
      "-y",
      "-f", "s16le",
      "-ar", String(sampleRate || 16000),
      "-ac", "1",
      "-i", tempPcmPath,
      "-af", "volume=18dB",
      "-codec:a", "libmp3lame",
      "-b:a", "64k",
      tempMp3Path
    ];

    await new Promise<void>((resolve, reject) => {
      const ffmpeg = spawn(ffmpegPath, ffmpegArgs);
      let stderr = "";
      ffmpeg.stderr.on("data", (data) => { stderr += data.toString(); });
      ffmpeg.on("close", (code) => {
        if (code === 0) resolve();
        else reject(new Error(`FFmpeg failed with code ${code}: ${stderr}`));
      });
    });

    const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
    const mp3Buffer = fs.readFileSync(tempMp3Path);
    const storagePath = `voice-inbox/${busId}-${Date.now()}.mp3`;
    const file = bucket.file(storagePath);
    await file.save(mp3Buffer, { metadata: { contentType: "audio/mpeg" } });

    const duration = Math.round(req.body.length / 2 / (Number(sampleRate) || 16000));
    const docRef = await db.collection("voiceRequests").add({
      busId,
      status: "STORED",
      storagePath,
      durationSeconds: duration,
      sizeBytes: mp3Buffer.length,
      uploadedAt: new Date().toISOString(),
    });

    fs.unlinkSync(tempPcmPath);
    fs.unlinkSync(tempMp3Path);

    console.log(`[VOICE] Stored MP3 for ${busId} (${mp3Buffer.length} bytes, ${duration}s)`);
    res.status(201).json({ message: "Voice message stored", voiceId: docRef.id });
  } catch (error: any) {
    if (fs.existsSync(tempPcmPath)) fs.unlinkSync(tempPcmPath);
    if (fs.existsSync(tempMp3Path)) fs.unlinkSync(tempMp3Path);
    console.error("[VOICE] Upload failed:", error.message);
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 20. Delete a voice recording (Firestore + Storage)
// ==========================================
router.delete("/voice/:voiceId", async (req: Request, res: Response) => {
  try {
    const { voiceId } = req.params;
    const docRef = db.collection("voiceRequests").doc(voiceId);
    const doc = await docRef.get();
    if (!doc.exists) {
      res.status(404).json({ error: "Voice recording not found" });
      return;
    }
    const data = doc.data();
    const storagePath = data?.storagePath;
    
    await docRef.delete();
    
    if (storagePath) {
      const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
      const file = bucket.file(storagePath);
      await file.delete().catch(() => {
        console.log(`[STORAGE] Voice ${storagePath} already gone.`);
      });
    }
    
    res.status(200).json({ message: "Voice recording deleted" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 21. Admin voice message as raw PCM for bus speaker
// ==========================================
router.get("/audio/pcm", async (req: Request, res: Response) => {
  const stamp = `${Date.now()}_${Math.floor(Math.random() * 1e6)}`;
  const tmpIn = path.join(os.tmpdir(), `play_${stamp}.webm`);
  const tmpOut = path.join(os.tmpdir(), `play_${stamp}.pcm`);
  try {
    const storagePath = String(req.query.path || "");
    if (!/^audio\/[A-Za-z0-9._-]+$/.test(storagePath) || storagePath.includes("..")) {
      res.status(400).json({ error: "Invalid audio path" });
      return;
    }
    const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
    const file = bucket.file(storagePath);
    const [exists] = await file.exists();
    if (!exists) {
      res.status(404).json({ error: "Audio not found" });
      return;
    }
    await file.download({ destination: tmpIn });

    const ffmpegArgs = [
      "-hide_banner", "-loglevel", "error", "-y",
      "-i", tmpIn,
      "-t", "60",
      "-f", "s16le", "-ar", "16000", "-ac", "1",
      tmpOut,
    ];
    await new Promise<void>((resolve, reject) => {
      const ff = spawn("ffmpeg", ffmpegArgs);
      let stderr = "";
      ff.stderr.on("data", (d) => { stderr += d.toString(); });
      ff.on("error", (e) => reject(e));
      ff.on("close", (code) => (code === 0 ? resolve() : reject(new Error(`FFmpeg failed with code ${code}: ${stderr}`))));
    });

    const pcm = fs.readFileSync(tmpOut);
    res.status(200)
      .set({ "Content-Type": "application/octet-stream", "Content-Length": String(pcm.length) })
      .send(pcm);
  } catch (error: any) {
    console.error("[AUDIO] pcm conversion failed:", error.message);
    res.status(500).json({ error: error.message });
  } finally {
    if (fs.existsSync(tmpIn)) fs.unlinkSync(tmpIn);
    if (fs.existsSync(tmpOut)) fs.unlinkSync(tmpOut);
  }
});

// ==========================================
// 22. DELETE single audio broadcast by ID (ESP32 or Admin)
// ==========================================
router.delete("/audio/:id", async (req: Request, res: Response) => {
  try {
    const { id } = req.params;
    const docRef = db.collection("audioBroadcasts").doc(id);
    const doc = await docRef.get();
    if (!doc.exists) {
      res.status(404).json({ error: "Audio broadcast not found" });
      return;
    }
    const data = doc.data();
    const busId = data?.busId;
    const storagePath = data?.storagePath;

    await docRef.delete();

    if (storagePath) {
      const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");
      const file = bucket.file(storagePath);
      await file.delete().catch(() => {
        console.log(`[STORAGE] Audio ${storagePath} already gone.`);
      });
    }

    if (busId) {
      mqttClient.publish(`smartbus/${busId}/audio`, JSON.stringify({
        action: "DELETE_AUDIO",
        id
      }));
    }

    res.status(200).json({ message: "Audio broadcast deleted" });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 23. DELETE all audio broadcasts for a bus (ESP32 Delete All)
// ==========================================
router.delete("/audio/bus/:busId", async (req: Request, res: Response) => {
  try {
    const { busId } = req.params;
    const count = await clearAllAudioBroadcastsForBus(busId);
    res.status(200).json({ message: "All audio broadcasts cleared", count });
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

// ==========================================
// 24. Check if a bus currently has an active trip (for ESP32 OLED sync)
// ==========================================
router.get("/active/:busId", async (req: Request, res: Response) => {
  try {
    const busId = req.params.busId as string;
    const active = await db.collection("trips")
      .where("busId", "==", busId)
      .where("status", "==", "IN_PROGRESS")
      .limit(1)
      .get();

    if (active.empty) {
      res.json({ active: false, tripId: null });
    } else {
      res.json({ active: true, tripId: active.docs[0].id });
    }
  } catch (error: any) {
    res.status(500).json({ error: error.message });
  }
});

export default router;