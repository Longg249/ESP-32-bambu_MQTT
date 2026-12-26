'use strict';

const https = require('node:https');
const readline = require('node:readline');

const REGIONS = {
  global: { api: 'api.bambulab.com', mqtt: 'us.mqtt.bambulab.com' },
  cn: { api: 'api.bambulab.cn', mqtt: 'cn.mqtt.bambulab.com' },
};

function reqJson(host, method, path, body, token) {
  return new Promise((resolve, reject) => {
    const payload = body ? JSON.stringify(body) : null;
    const headers = {
      'User-Agent': 'bambu-printer-statusbar/1.2.0',
      'X-BBL-Client-Name': 'bambu-printer-statusbar',
      'X-BBL-Client-Type': 'ide-extension',
      'X-BBL-Client-Version': '01.02.00.00',
      Accept: 'application/json',
      'Content-Type': 'application/json',
    };
    if (token) headers.Authorization = `Bearer ${token}`;
    if (payload) headers['Content-Length'] = Buffer.byteLength(payload, 'utf8');

    const r = https.request({ hostname: host, port: 443, path, method, headers, timeout: 12000 }, (res) => {
      const chunks = [];
      res.on('data', (c) => chunks.push(c));
      res.on('end', () => {
        const text = Buffer.concat(chunks).toString('utf8');
        let json = null;
        try { json = text ? JSON.parse(text) : null; } catch {}
        resolve({ status: res.statusCode || 0, text, json });
      });
    });
    r.on('timeout', () => r.destroy(new Error('Timeout')));
    r.on('error', reject);
    if (payload) r.write(payload);
    r.end();
  });
}

function uidFromJwt(tok) {
  const parts = String(tok || '').split('.');
  if (parts.length !== 3) return null;
  try {
    const b64 = parts[1].replace(/-/g, '+').replace(/_/g, '/');
    const p = JSON.parse(Buffer.from(b64 + '='.repeat((4 - (b64.length % 4)) % 4), 'base64').toString('utf8'));
    if (p.username) return String(p.username).trim();
    if (p.uid !== undefined) return String(p.uid).startsWith('u_') ? String(p.uid) : `u_${p.uid}`;
  } catch {}
  return null;
}

async function getUser(apiHost, tok) {
  const fromJwt = uidFromJwt(tok);
  if (fromJwt) return fromJwt;
  const res = await reqJson(apiHost, 'GET', '/v1/design-user-service/my/preference', null, tok);
  const uid = res.json && (res.json.uid || (res.json.data && res.json.data.uid));
  if (!uid) throw new Error(`Khong lay duoc UID (HTTP ${res.status})`);
  return String(uid).startsWith('u_') ? String(uid) : `u_${uid}`;
}

(async () => {
  const rl = readline.createInterface({ input: process.stdin, output: process.stdout });
  const ask = (q) => new Promise((res) => rl.question(q, res));
  try {
    const regKey = (await ask('Region (global/cn, Enter = global): ')).trim().toLowerCase() === 'cn' ? 'cn' : 'global';
    const { api, mqtt } = REGIONS[regKey];
    const email = (await ask('Bambu Email: ')).trim();
    const pass = await ask('Bambu Password: ');

    let res = await reqJson(api, 'POST', '/v1/user-service/user/login', { account: email, password: pass, apiError: '' });
    if (res.json && res.json.loginType === 'verifyCode') {
      await reqJson(api, 'POST', '/v1/user-service/user/sendemail/code', { email, type: 'codeLogin' });
      const code = (await ask('Nhap ma 6 so tu email: ')).trim();
      res = await reqJson(api, 'POST', '/v1/user-service/user/login', { account: email, code });
    } else if (res.json && res.json.loginType === 'tfa' && res.json.tfaKey) {
      const code = (await ask('Nhap ma 2FA: ')).trim();
      res = await reqJson(api, 'POST', '/v1/user-service/user/login', { tfaKey: res.json.tfaKey, tfaCode: code });
    }

    const tok = res.json && res.json.accessToken;
    if (!tok) throw new Error((res.json && (res.json.message || res.json.error)) || `HTTP ${res.status}`);
    const user = await getUser(api, tok);

    console.log('\n=== DAN VAO HU-061 ===');
    console.log('Host : ' + mqtt);
    console.log('User : ' + user);
    console.log('Token: ' + tok);
  } catch (e) {
    console.error('Loi:', e.message);
  } finally {
    rl.close();
  }
})();
