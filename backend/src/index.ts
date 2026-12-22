import "./firebase.ts";
import express from "express";
import cors from "cors";
import authRoutes from "./routes/auth.ts";
import tripRoutes from "./routes/trips.ts";
import mqtt from "mqtt";
import emergencyRoutes from "./routes/emergency.ts";
import { getFirestore } from "firebase-admin/firestore";
import { getStorage } from "firebase-admin/storage";

const app = express();
const PORT = process.env.BACKEND_PORT || 5000;
const db = getFirestore();

// Connect to EMQX Cloud Broker
export const mqttClient = mqtt.connect("mqtts://nf9aa1f2.ala.asia-southeast1.emqxsl.com:8883", {
  username: "SMART-BUS",
  password: "uftbsmartbus@"
});

mqttClient.on("connect", () => {
  console.log("✅ [MQTT] Connected to EMQX Cloud Broker");
});

mqttClient.on("error", (err) => {
  console.error("❌ [MQTT] Error:", err.message);
});

// 1. Raw binary handler for ESP32 PCM voice upload (50 MB limit)
app.use("/api/trips/voice/upload", express.raw({ type: "application/octet-stream", limit: "50mb" }));

// 2. Large JSON limit specifically for Admin broadcast audio (fixes 413 Payload Too Large)
app.use("/api/trips/audio/send", express.json({ limit: "50mb" }));

app.use(cors());
app.use(express.json({ limit: "10mb" }));

app.use("/api/auth", authRoutes);
app.use("/api/trips", tripRoutes);
app.use("/api/emergency", emergencyRoutes);

// ==========================================
// AUTO-CLEANUP: 2-Hour TTL for Voice Broadcasts
// Deletes expired audioBroadcasts from Firestore + Storage
// and notifies ESP32 via MQTT { action: "DELETE_AUDIO", id }
// ==========================================
async function cleanupExpiredAudioBroadcasts() {
  try {
    const nowIso = new Date().toISOString();
    const snapshot = await db.collection("audioBroadcasts")
      .where("expiresAt", "<=", nowIso)
      .get();

    if (snapshot.empty) return;

    const batch = db.batch();
    const bucket = getStorage().bucket("uftb-smartbus-dev.appspot.com");

    for (const doc of snapshot.docs) {
      const data = doc.data();
      const busId = data.busId;
      const storagePath = data.storagePath;

      if (storagePath) {
        await bucket.file(storagePath).delete().catch(() => {
          console.log(`[TTL] Storage file already gone: ${storagePath}`);
        });
      }

      batch.delete(doc.ref);

      if (busId) {
        mqttClient.publish(
          `smartbus/${busId}/audio`,
          JSON.stringify({ action: "DELETE_AUDIO", id: doc.id })
        );
      }
    }

    await batch.commit();
    console.log(`[TTL] Cleaned up ${snapshot.size} expired audio broadcast(s)`);
  } catch (err: any) {
    console.error("[TTL] Cleanup failed:", err.message);
  }
}

setInterval(cleanupExpiredAudioBroadcasts, 10 * 60 * 1000);
setTimeout(cleanupExpiredAudioBroadcasts, 30 * 1000);

app.listen(PORT, () => {
  console.log("========================================");
  console.log(`UFTB SmartBus Backend running on http://localhost:${PORT}`);
  console.log("========================================");
});