const express = require('express');
const http = require('http');
const WebSocket = require('ws');
const path = require('path');

const app = express();
const server = http.createServer(app);
const wss = new WebSocket.Server({ server });

app.use(express.static(path.join(__dirname, 'public')));

// デバイス状態を保持
const clients = new Map();

wss.on('connection', (ws, req) => {
    let ip = req.socket.remoteAddress.replace('::ffff:', '');
    console.log(`[New Connection] IP: ${ip}`);

    // デフォルト設定
    ws.isUI = false;

    ws.on('message', (message) => {
        try {
            const data = JSON.parse(message);
            
            // --- UIからのメッセージ ---
            if (data.type === 'ui_init') {
                ws.isUI = true;
                console.log(`[UI Connected] ${ip}`);
                broadcastDeviceList();
                return;
            }

            if (data.type === 'command') {
                const targetIp = data.targetIp;
                sendToDevice(targetIp, { type: 'command', command: data.command });
                return;
            }
// wss.on('message') 内の data.type === 'command' 判定付近に以下を追加
if (data.type === 'set_monitor') {
    // UIから届いた監視設定をそのままESP32へ転送
    sendToDevice(data.targetIp, {
        type: 'set_monitor',
        host: data.host,
        port: parseInt(data.port),
        enabled: data.enabled
    });
    return;
}


            // --- ESP32からのメッセージ ---
            // メッセージが来たらESP32とみなして登録
            updateDeviceStatus(ip, ws, data);
            
            // UIだけに最新の状態を通知
            broadcastDeviceList();

        } catch (e) {
            console.error('JSON Parse Error:', e);
        }
    });

    ws.on('close', () => {
        if (ws.isUI) {
            console.log(`[UI Disconnected] ${ip}`);
        } else {
            console.log(`[ESP32 Disconnected] ${ip}`);
            if (clients.has(ip)) {
                const device = clients.get(ip);
                device.info.online = false;
                device.ws = null;
                broadcastDeviceList();
            }
        }
    });
});

// updateDeviceStatus 関数を以下のように修正・強化
function updateDeviceStatus(ip, ws, data) {
    let device = clients.get(ip);
    const now = new Date().toLocaleString();
    
    if (!device) {
        device = {
            ws: ws,
            info: { 
                ip, 
                online: true, 
                lastSeen: now, 
                state: 'NORMAL', 
                verified: false, // 現場確認フラグを追加
                messages: [] 
            }
        };
    } else {
        device.ws = ws;
        device.info.online = true;
        device.info.lastSeen = now;
    }

    if (data.type) {
        device.info.messages.unshift(`[${now.split(' ')[1]}] ${data.type}`);
        if (device.info.messages.length > 5) device.info.messages.pop();

        // 現場確認状態の同期
        if (data.verified !== undefined) {
            device.info.verified = data.verified;
        }

        // 状態判定の修正
        if (data.type === 'alarm_on' || data.type === 'alarm_reactivated') {
            device.info.state = 'ALARM_ACTIVE';
        } else if (data.type === 'muted') {
            device.info.state = 'ALARM_MUTED';
        } else if (data.type === 'alarm_off') {
            device.info.state = 'NORMAL';
        }
    }
    clients.set(ip, device);
}


function broadcastDeviceList() {
    const deviceList = Array.from(clients.values()).map(d => d.info);
    const payload = JSON.stringify({ type: 'device_list', devices: deviceList });

    wss.clients.forEach((client) => {
        // UI（ブラウザ）だけに送る
        if (client.readyState === WebSocket.OPEN && client.isUI === true) {
            client.send(payload);
        }
    });
}

function sendToDevice(targetIp, jsonCmd) {
    const device = clients.get(targetIp);
    if (device && device.ws && device.ws.readyState === WebSocket.OPEN) {
        device.ws.send(JSON.stringify(jsonCmd));
        console.log(`[Sent to ESP32] ${targetIp}:`, jsonCmd);
    }
}

server.listen(8080, () => {
    console.log(`Server started on http://localhost:8080`);
});
