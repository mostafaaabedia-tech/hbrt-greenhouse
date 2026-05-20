/*
 * ╔══════════════════════════════════════════════════════╗
 * ║      HBRT Smart Greenhouse — Cloud Relay Server     ║
 * ║      Node.js + Express + WebSocket                  ║
 * ╚══════════════════════════════════════════════════════╝
 */

const express   = require("express");
const http      = require("http");
const WebSocket = require("ws");
const path      = require("path");

const app    = express();
const server = http.createServer(app);
const wss    = new WebSocket.Server({ server });

/* ── SERVE STATIC FILES ── */
app.use(express.static(path.join(__dirname, "public")));

/* ── HEALTH CHECK (keeps Railway from sleeping) ── */
app.get("/health", (req, res) => res.status(200).send("OK"));

/* ── ROOT ── */
app.get("/", (req, res) => {
  res.sendFile(path.join(__dirname, "public", "index.html"));
});

/* ── STATE ── */
let espSocket    = null;      // the ESP32 connection
let lastData     = null;      // last known sensor snapshot
let totalClients = 0;

/* ── BROADCAST TO ALL BROWSERS ── */
function broadcast(msg, skip = null) {
  wss.clients.forEach(client => {
    if (client !== skip && client.readyState === WebSocket.OPEN) {
      client.send(msg);
    }
  });
}

/* ── WEBSOCKET LOGIC ── */
wss.on("connection", (ws, req) => {
  totalClients++;
  const ip = req.socket.remoteAddress;
  console.log(`[+] Client connected — IP: ${ip}  Total: ${totalClients}`);

  /* Send last known data immediately so the browser renders on load */
  if (lastData) {
    ws.send(JSON.stringify(lastData));
  }

  ws.on("message", (raw) => {
    const msg = raw.toString();

    let data;
    try {
      data = JSON.parse(msg);
    } catch {
      console.warn("Invalid JSON received");
      return;
    }

    /* ── ESP32 identification ── */
    if (data.device === "esp32") {
      espSocket = ws;
      lastData  = data;  // cache latest sensor state
      console.log(`[ESP32] T:${data.temperature}°C  H:${data.humidity}%  Soil:${data.soil}%  Water:${data.water}%`);

      // Forward to all browser clients
      broadcast(msg, ws);
      return;
    }

    /* ── Browser control command → forward to ESP32 ── */
    if (data.device && espSocket && espSocket.readyState === WebSocket.OPEN) {
      console.log(`[CMD] ${data.device} → ${data.value}`);
      espSocket.send(msg);

      // Echo back to all browsers so their UI syncs
      broadcast(msg, null);
    }
  });

  ws.on("close", () => {
    totalClients--;
    if (ws === espSocket) {
      espSocket = null;
      console.log("[ESP32] Disconnected");

      // Notify browsers
      broadcast(JSON.stringify({ event: "esp_offline" }));
    } else {
      console.log(`[-] Browser disconnected  Total: ${totalClients}`);
    }
  });

  ws.on("error", (err) => {
    console.error("WS error:", err.message);
  });
});

/* ── KEEP ALIVE PING (prevents proxy timeouts) ── */
setInterval(() => {
  wss.clients.forEach(client => {
    if (client.readyState === WebSocket.OPEN) {
      client.ping();
    }
  });
}, 25000);

/* ── START ── */
const PORT = process.env.PORT || 8080;
server.listen(PORT, () => {
  console.log("╔════════════════════════════════╗");
  console.log("║  HBRT Greenhouse Server Ready  ║");
  console.log(`║  http://localhost:${PORT}         ║`);
  console.log("╚════════════════════════════════╝");
});
