import React, { useState, useEffect } from 'react';
import { MapContainer, TileLayer, Marker, Popup, Polyline, useMap } from 'react-leaflet';
import 'leaflet/dist/leaflet.css';
import L from 'leaflet';
import { getFirestore, doc, onSnapshot, collection, query, where } from "firebase/firestore";
import { connectFirestoreEmulator } from "firebase/firestore";
import { useAuth } from '../context/AuthContext';

// 1. Fix Leaflet Default Icons
import icon from 'leaflet/dist/images/marker-icon.png';
import iconShadow from 'leaflet/dist/images/marker-shadow.png';
let DefaultIcon = L.icon({ iconUrl: icon, shadowUrl: iconShadow, iconSize: [25, 41], iconAnchor: [12, 41] });
L.Marker.prototype.options.icon = DefaultIcon;

const db = getFirestore();

// FIXED: Only connect to emulator if running on localhost
if (window.location.hostname === 'localhost' || window.location.hostname === '127.0.0.1') {
  connectFirestoreEmulator(db, "127.0.0.1", 8080);
}

// --- Bangladesh date/time helpers (12h AM/PM, Asia/Dhaka) ---
function formatBDDate(ts: any): string {
  if (!ts) return "--";
  const d = new Date(ts);
  if (isNaN(d.getTime())) return "--";
  return d.toLocaleDateString("en-GB", {
    timeZone: "Asia/Dhaka",
    day: "2-digit",
    month: "short",
    year: "numeric",
  });
}

function formatBDTime(ts: any): string {
  if (!ts) return "--";
  const d = new Date(ts);
  if (isNaN(d.getTime())) return "--";
  return d.toLocaleTimeString("en-US", {
    timeZone: "Asia/Dhaka",
    hour: "2-digit",
    minute: "2-digit",
    second: "2-digit",
    hour12: true,
  });
}

// Custom Zoom Controls
function CustomZoomControls() {
  const map = useMap();
  return (
    <div style={{ position: "absolute", top: 60, right: 12, zIndex: 1000, display: "flex", flexDirection: "column", gap: 8 }}>
      <button onClick={() => map.zoomIn()} style={{ width: 36, height: 36, background: "white", border: "1px solid #cbd5e1", borderRadius: 8, fontSize: 20, fontWeight: "bold", cursor: "pointer", display: "flex", alignItems: "center", justifyContent: "center", boxShadow: "0 1px 3px rgba(0,0,0,0.2)" }}>+</button>
      <button onClick={() => map.zoomOut()} style={{ width: 36, height: 36, background: "white", border: "1px solid #cbd5e1", borderRadius: 8, fontSize: 20, fontWeight: "bold", cursor: "pointer", display: "flex", alignItems: "center", justifyContent: "center", boxShadow: "0 1px 3px rgba(0,0,0,0.2)" }}>-</button>
    </div>
  );
}

// Component to auto-follow the bus
function MapFollower({ center }: { center: [number, number] }) {
  const map = useMap();
  useEffect(() => {
    map.panTo(center);
  }, [center, map]);
  return null;
}

export default function LiveMap({ userRole = "operator", targetBusId = "BUS-01" }: { userRole?: string, targetBusId?: string }) {
  const { user } = useAuth();
  const [busData, setBusData] = useState<any>(null);
  const [busName, setBusName] = useState<string>("");
  const [history, setHistory] = useState<[number, number][]>([]);
  const [requests, setRequests] = useState<any[]>([]);
  const [attendance, setAttendance] = useState<any[]>([]); 
  const [loading, setLoading] = useState(true);
  const [isStale, setIsStale] = useState(false);
  const [checking, setChecking] = useState(true); 

  const isOperator = userRole === "operator" || userRole === "admin";
  const defaultCenter: [number, number] = [24.065111, 90.222806];

  const busIcon = new L.DivIcon({
    html: `<div style="font-size: 28px; filter: drop-shadow(0 2px 4px rgba(0,0,0,0.3));">🚌</div>`,
    className: 'bus-icon',
    iconSize: [36, 36],
    iconAnchor: [18, 18]
  });

  const studentIcon = new L.DivIcon({
    html: `<div style="background-color: #10b981; width: 16px; height: 16px; border-radius: 50%; border: 2px solid white; box-shadow: 0 0 4px rgba(0,0,0,0.5);"></div>`,
    className: 'student-icon',
    iconSize: [20, 20],
    iconAnchor: [10, 10]
  });

  // 0. Fetch bus name
  useEffect(() => {
    if (!targetBusId) return;
    const unsub = onSnapshot(doc(db, "buses", targetBusId), (docSnap) => {
      if (docSnap.exists()) {
        setBusName(docSnap.data().busName || targetBusId);
      } else {
        setBusName(targetBusId);
      }
    });
    return () => unsub();
  }, [targetBusId]);

  // 1. Listen to Bus Location
  useEffect(() => {
    if (!targetBusId) return;
    setLoading(true);
    const unsub = onSnapshot(doc(db, "buses", targetBusId), (docSnap) => {
      if (docSnap.exists() && docSnap.data().lastLocation) {
        const data = docSnap.data().lastLocation;
        setBusData(data);
        const ageSeconds = (new Date().getTime() - new Date(data.updatedAt).getTime()) / 1000;
        setIsStale(ageSeconds > 15);
      } else {
        setBusData(null);
        setIsStale(false);
      }
      setChecking(false);
      setLoading(false);
    });
    return () => unsub();
  }, [targetBusId]);

  // 2. Listen to GPS History
  useEffect(() => {
    if (!targetBusId) return;
    const q = query(collection(db, "gpsHistory"), where("busId", "==", targetBusId));
    const unsub = onSnapshot(q, (snapshot) => {
      const docs = snapshot.docs.map(doc => doc.data());
      docs.sort((a, b) => new Date(a.timestamp).getTime() - new Date(b.timestamp).getTime());
      const points: [number, number][] = docs.map(data => [Number(data.lat), Number(data.lng)]);
      setHistory(points);
    });
    return () => unsub();
  }, [targetBusId]);

  // 3. Listen to Student Requests
  useEffect(() => {
    if (!targetBusId) return;
    const q = query(collection(db, "busRequests"), where("busId", "==", targetBusId));
    const unsub = onSnapshot(q, (snapshot) => {
      const list = snapshot.docs.map(d => d.data())
        .filter(r => r.lat !== undefined && r.lng !== undefined);
      setRequests(list);
    });
    return () => unsub();
  }, [targetBusId]);

  // 4. Listen to Attendance (Operator/Admin only)
  useEffect(() => {
    if (!isOperator || !targetBusId) {
      setAttendance([]); 
      return;
    }

    const q = query(collection(db, "tripAttendance"), where("busId", "==", targetBusId));
    const unsub = onSnapshot(q, (snapshot) => {
      const list = snapshot.docs.map(d => d.data());
      setAttendance(list);
    });
    return () => unsub();
  }, [isOperator, targetBusId]);

  // 5. Stale data checker
  useEffect(() => {
    if (!busData || !busData.updatedAt) return;
    const interval = setInterval(() => {
      const lastUpdate = new Date(busData.updatedAt).getTime();
      const now = new Date().getTime();
      setIsStale((now - lastUpdate) / 1000 > 15);
    }, 1000);
    return () => clearInterval(interval);
  }, [busData]);

  const calcDistance = (lat1: number, lng1: number, lat2: number, lng2: number) => {
    const R = 6371;
    const dLat = (lat2 - lat1) * Math.PI / 180;
    const dLng = (lng2 - lng1) * Math.PI / 180;
    const a = Math.sin(dLat/2) * Math.sin(dLat/2) +
              Math.cos(lat1 * Math.PI / 180) * Math.cos(lat2 * Math.PI / 180) * 
              Math.sin(dLng/2) * Math.sin(dLng/2);
    const c = 2 * Math.atan2(Math.sqrt(a), Math.sqrt(1-a));
    return (R * c).toFixed(2);
  };

  // --- Derived: latest attendance state per studentName (BOARDING / EXIT) ---
  // Use it so "already boarded" is TRUE only if the latest state is BOARDING.
  const latestAttendanceByStudent = (() => {
    const map = new Map<string, any>();
    for (const att of attendance) {
      const key = att.studentName || att.uid;
      if (!key) continue;
      const prev = map.get(key);
      if (!prev || new Date(att.timestamp).getTime() > new Date(prev.timestamp).getTime()) {
        map.set(key, att);
      }
    }
    return map;
  })();

  if (loading) return <div style={{ padding: 20 }}>Loading Map...</div>;
  const center: [number, number] = busData ? [busData.lat, busData.lng] : defaultCenter;

  return (
    <div style={{ display: "flex", flexDirection: "column", width: "100%" }}>
      
      {/* STICKY BANNER */}
      <div style={{ position: "sticky", top: 0, zIndex: 1000, background: "#f3f4f6", padding: "16px 32px" }}>
        {!busData && (
          <div style={{ background: "#fef3c7", padding: "16px", borderRadius: 8, textAlign: "center", fontWeight: "bold", color: "#b45309", border: "1px solid #f59e0b" }}>
            ⚠️ Waiting for {busName} ({targetBusId}) to send GPS data...
          </div>
        )}
        {busData && !isStale && !checking && (
          <div style={{ background: "#dcfce7", padding: "12px 24px", borderRadius: 8, display: "flex", justifyContent: "space-between", fontWeight: "bold", color: "#166534", border: "1px solid #10b981" }}>
            <span>🟢 {busName} ({targetBusId}) is {busData.status} at {busData.speed} km/h</span>
            <span>Live: {formatBDDate(busData.updatedAt)} {formatBDTime(busData.updatedAt)}</span>
          </div>
        )}
        {busData && isStale && !checking && (
          <div style={{ background: "#fee2e2", padding: "12px 24px", borderRadius: 8, display: "flex", justifyContent: "space-between", fontWeight: "bold", color: "#991b1b", border: "1px solid #ef4444" }}>
            <span>🔴 {busName} ({targetBusId}) GPS OFFLINE - Last known location</span>
            <span>Last Seen: {formatBDDate(busData.updatedAt)} {formatBDTime(busData.updatedAt)}</span>
          </div>
        )}
      </div>

      {/* MAP */}
      <div style={{ padding: "0 32px 32px 32px" }}>
        <div style={{ position: "relative", height: "600px", width: "100%", borderRadius: 12, overflow: "hidden", boxShadow: "0 1px 3px rgb(0 0 0 / 0.1)" }}>
          <MapContainer center={center} zoom={14} style={{ height: "100%", width: "100%" }} zoomControl={false}>
            <TileLayer url="https://{s}.tile.openstreetmap.org/{z}/{x}/{y}.png" />
            
            <CustomZoomControls />
            {busData && <MapFollower center={center} />}

            {/* GPS Trail */}
            {history.length > 1 && (
              <Polyline positions={history} color="#3b82f6" weight={5} opacity={0.8} />
            )}

            {/* Current Bus Position */}
            {busData && (
              <Marker position={center} icon={isOperator ? busIcon : DefaultIcon}>
                <Popup>
                  <div style={{ textAlign: "center" }}>
                    <strong>{busName} ({targetBusId})</strong><br />
                    Status: <span style={{ color: isStale ? "red" : "green" }}>{isStale ? "OFFLINE" : busData.status}</span><br />
                    Speed: {busData.speed} km/h<br />
                    <small>Updated: {formatBDDate(busData.updatedAt)} {formatBDTime(busData.updatedAt)}</small>
                  </div>
                </Popup>
              </Marker>
            )}

            {/* Student Requests */}
            {requests.map((req, idx) => {
              const isSelf = req.studentId === user?.uid || req.studentName === user?.displayName;
              const distanceNum = busData ? Number(calcDistance(busData.lat, busData.lng, req.lat, req.lng)) : 999;
              const busIsHere = distanceNum < 0.05 && busData?.speed < 2;
              // NEW: only hide the pin if the student's LATEST attendance state is BOARDING.
              const latestAtt = latestAttendanceByStudent.get(req.studentName);
              const hasBoarded = latestAtt ? latestAtt.type === "BOARDING" : false;
              
              if (hasBoarded || busIsHere) return null;
              if (!isOperator && !isSelf) return null;

              return (
                <React.Fragment key={idx}>
                  {busData && (
                    <Polyline 
                      positions={[[busData.lat, busData.lng], [req.lat, req.lng]]} 
                      color="#10b981" 
                      weight={3} 
                      dashArray="5, 10" 
                    />
                  )}
                  
                  <Marker position={[req.lat, req.lng]} icon={isOperator ? studentIcon : DefaultIcon}>
                    <Popup>
                      <strong>{req.studentName}</strong><br />
                      Message: {req.message}<br />
                      <strong>Distance:</strong> {distanceNum} km
                    </Popup>
                  </Marker>
                </React.Fragment>
              );
            })}
          </MapContainer>
        </div>
      </div>
    </div>
  );
}