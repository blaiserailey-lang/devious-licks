#!/usr/bin/env node
// End-to-end test of online play without a Mac: the app's online code
// (src/online.js) for a host and a guest, the room-code service
// (netlify/rooms-core.mjs) on a local web server, and two real Devious Licks
// Players (built for this machine, with the stand-in core) playing each other.
//
//   node scripts/test-online.js --player <dl-player> --core <test core> [--frames 600]
//
// Passes when the guest finds the host through a room code, both games run to
// the last frame, and both end in the same state.
'use strict';
const http = require('http');
const { spawn } = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { Online } = require('../src/online');

const args = process.argv.slice(2);
const opt = (name, def) => (args.indexOf(`--${name}`) >= 0 ? args[args.indexOf(`--${name}`) + 1] : def);
const player = opt('player');
const core = opt('core');
const frames = Number(opt('frames', '600'));
if (!player || !core) {
  console.error('usage: test-online.js --player <dl-player> --core <core> [--frames n]');
  process.exit(2);
}
const work = fs.mkdtempSync(path.join(os.tmpdir(), 'dl-online-'));
const rom = path.join(work, 'game.bin');
fs.writeFileSync(rom, 'not a real game, but the same file on both sides');
const GAME = { id: 'local-test', title: 'Test Football', core: 'n64', sha256: 'c'.repeat(64) };

function memoryStore() {
  const data = new Map();
  let n = 0;
  return {
    async getWithMetadata(key) {
      const e = data.get(key);
      return e ? { data: JSON.parse(e.value), etag: e.etag } : null;
    },
    async setJSON(key, value, { onlyIfNew, onlyIfMatch } = {}) {
      const e = data.get(key);
      if ((onlyIfNew && e) || (onlyIfMatch && (!e || e.etag !== onlyIfMatch))) return { modified: false };
      data.set(key, { value: JSON.stringify(value), etag: `"${++n}"` });
      return { modified: true };
    },
    async delete(key) {
      data.delete(key);
    },
  };
}

(async () => {
  const { handle } = await import('../netlify/rooms-core.mjs');
  const store = memoryStore();
  const hits = [];
  const server = http.createServer(async (req, res) => {
    let body = '';
    for await (const chunk of req) body += chunk;
    const request = new Request(`http://127.0.0.1${req.url}`, { method: req.method, headers: req.headers, body: ['GET', 'HEAD'].includes(req.method) ? undefined : body });
    const answer = await handle(request, { store });
    hits.push(`${req.method} ${req.url.replace(/\/api\/rooms/, '')} ${answer.status}`);
    res.writeHead(answer.status, Object.fromEntries(answer.headers));
    res.end(await answer.text());
  });
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const service = `http://127.0.0.1:${server.address().port}/api/rooms`;

  const players = {};
  const makeApp = (name, seed) => {
    const states = [];
    const online = new Online({
      version: '0.5.0',
      fetch: (url, init) => fetch(url, init),
      service,
      games: () => [GAME],
      send: (s) => {
        states.push(s);
        console.log(`[${name}] ${s.phase}${s.code ? ` ${s.code}` : ''}${s.message ? `: ${s.message}` : ''}${s.rtt !== undefined ? ` (${s.rtt} ms, delay ${s.delay})` : ''}`);
      },
      // What main.js does, with the test switches for a player on this machine.
      launch: (game, role, session, handlers) => {
        const child = spawn(player, ['--core', core, '--rom', rom, '--title', `${name}`, '--save-dir', path.join(work, name), '--system-dir', work, '--no-dialog',
          '--frames', String(frames), `--net-${role}`, '--net-session', session, '--net-local-test', '--net-no-stun', '--net-test-input', String(seed)],
        { stdio: ['pipe', 'pipe', 'pipe', 'pipe'], env: { ...process.env, SDL_AUDIODRIVER: 'dummy' } });
        const p = (players[name] = { out: '', err: '' });
        child.stdout.on('data', (d) => (p.out += d));
        child.stderr.on('data', (d) => (p.err += d));
        let buf = '';
        child.stdio[3].on('data', (d) => {
          buf += d;
          let nl;
          while ((nl = buf.indexOf('\n')) >= 0) {
            const line = buf.slice(0, nl);
            buf = buf.slice(nl + 1);
            handlers.event(JSON.parse(line));
          }
        });
        child.on('exit', (code) => {
          p.code = code;
          handlers.exit(code);
        });
        return child;
      },
    });
    return { online, states };
  };
  const host = makeApp('host', 5);
  const guest = makeApp('guest', 6);
  const until = (app, phases, seconds) => new Promise((resolve, reject) => {
    const t0 = Date.now();
    const tick = setInterval(() => {
      if (phases.includes(app.online.state.phase)) { clearInterval(tick); resolve(app.online.state); }
      else if (Date.now() - t0 > seconds * 1000) { clearInterval(tick); reject(new Error(`still "${app.online.state.phase}" after ${seconds} s`)); }
    }, 50);
  });

  let ok = false;
  try {
    // a code that does not exist, and a game this Mac doesn't have, are turned away
    await guest.online.join('ZZZZZZ');
    if (guest.online.state.phase !== 'error') throw new Error('an unknown code was not refused');
    await host.online.host(GAME.id);
    const waiting = await until(host, ['waiting', 'error'], 20);
    if (waiting.phase !== 'waiting') throw new Error(`host: ${waiting.message}`);
    await guest.online.join(waiting.code.toLowerCase());
    await Promise.all([until(host, ['playing', 'error'], 40), until(guest, ['playing', 'error'], 40)]);
    if (host.online.state.phase !== 'playing' || guest.online.state.phase !== 'playing') throw new Error('the two did not start playing');
    await Promise.all([until(host, ['ended', 'error'], frames / 60 + 40), until(guest, ['ended', 'error'], frames / 60 + 40)]);
    const end = (p) => (p.out.match(/memory ([0-9a-f]+)/) || [])[1];
    console.log(`[test] host ended ${host.online.state.phase} with memory ${end(players.host)}, guest ${guest.online.state.phase} with ${end(players.guest)}`);
    ok = host.online.state.phase === 'ended' && guest.online.state.phase === 'ended' && end(players.host) && end(players.host) === end(players.guest);
    // the room is closed once both are connected
    if (store && (await store.getWithMetadata(waiting.code))) { console.log('[test] the room was left open'); ok = false; }
  } catch (err) {
    console.log(`[test] ${err.message}`);
  }
  console.log(`[test] service: ${hits.join(', ')}`);
  if (!ok) for (const [name, p] of Object.entries(players)) console.log(`----- ${name}\n${p.err.split('\n').slice(-25).join('\n')}`);
  console.log(ok ? '[test] PASS: found each other by room code and played in step to the end' : '[test] FAIL');
  server.close();
  fs.rmSync(work, { recursive: true, force: true });
  process.exit(ok ? 0 : 1);
})();
