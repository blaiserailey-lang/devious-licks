#!/usr/bin/env node
// Online play test: starts two Devious Licks Players on this machine, one
// hosting and one joining, plays the library app's part between them (passing
// each one's addresses to the other) and checks that both games end in exactly
// the same state.
//
// Each side presses made-up buttons (a different series per side), so the two
// games only end alike if every press of both players reached both games on
// the right frame.
//
//   node player/test/netplay-test.js --player <dl-player> --core <core> [--rom <file>]
//        [--frames 600] [--latency <ms>] [--jitter <ms>] [--loss <0..1>]
//        [--drift <frame>]   spoil the guest's memory after that frame: the host
//                            has to notice and send its state over
//        [--delay <frames>] [--quit-guest-at <seconds>] [--timeout <seconds>]
//        [--check-every <frames>] [--host-arch <arch>] [--guest-arch <arch>] (macOS: arm64, x86_64)
//        [--option key=value]...
//
// With --latency/--jitter/--loss the two talk through a stand-in for a bad
// internet line in this script. Exit code 0 = the two games ended alike.
'use strict';
const { spawn } = require('child_process');
const dgram = require('dgram');
const fs = require('fs');
const os = require('os');
const path = require('path');
const crypto = require('crypto');

const args = process.argv.slice(2);
const opt = (name, def) => {
  const i = args.indexOf(`--${name}`);
  return i >= 0 && i + 1 < args.length ? args[i + 1] : def;
};
const extraOptions = [];
args.forEach((a, i) => a === '--option' && args[i + 1] && extraOptions.push('--option', args[i + 1]));

const player = opt('player');
const core = opt('core');
if (!player || !core) {
  console.error('usage: netplay-test.js --player <dl-player> --core <core> [--rom <file>] [--frames n] [--latency ms] [--jitter ms] [--loss p] [--drift frame]');
  process.exit(2);
}
const frames = Number(opt('frames', '600'));
const latency = Number(opt('latency', '0'));
const jitter = Number(opt('jitter', '0'));
const loss = Number(opt('loss', '0'));
const drift = opt('drift');
const fixedDelay = opt('delay');
const quitGuestAt = opt('quit-guest-at');
const checkEvery = opt('check-every');
const archOf = { host: opt('host-arch'), guest: opt('guest-arch') };
const timeout = Number(opt('timeout', String(Math.max(60, frames / 60 * 3 + 30))));
const work = fs.mkdtempSync(path.join(os.tmpdir(), 'dl-net-'));
let rom = opt('rom');
if (!rom) {
  rom = path.join(work, 'game.bin');
  fs.writeFileSync(rom, 'not a real game');
}
const session = crypto.randomBytes(8).toString('hex');
const impaired = latency > 0 || jitter > 0 || loss > 0;

function log(line) {
  console.log(`[test] ${line}`);
}

// ---------- the bad internet line ----------
// Two sockets: the host is told the guest lives at `forGuest`, the guest that
// the host lives at `forHost`. What arrives at one goes out of the other.
function makeLine() {
  const forHost = dgram.createSocket('udp4');
  const forGuest = dgram.createSocket('udp4');
  const ends = { host: null, guest: null };
  const stats = { passed: 0, dropped: 0 };
  const pass = (msg, out, to) => {
    if (!to) return;
    if (Math.random() < loss) {
      stats.dropped++;
      return;
    }
    stats.passed++;
    const wait = latency / 2 + Math.random() * jitter;
    setTimeout(() => out.send(msg, to.port, to.address), wait);
  };
  forHost.on('message', (msg, from) => {
    ends.guest = from; // the guest sends to the host's stand-in
    pass(msg, forGuest, ends.host);
  });
  forGuest.on('message', (msg, from) => {
    ends.host = from;
    pass(msg, forHost, ends.guest);
  });
  return new Promise((resolve) => {
    let bound = 0;
    const done = () => ++bound === 2 && resolve({ forHost, forGuest, ends, stats });
    forHost.bind(0, '127.0.0.1', done);
    forGuest.bind(0, '127.0.0.1', done);
  });
}

// ---------- one player ----------
function start(role, seed) {
  const a = ['--core', core, '--rom', rom, '--title', `net test ${role}`, '--save-dir', path.join(work, role, 'saves'), '--system-dir', path.join(work, 'system'),
    '--no-dialog', '--frames', String(frames), `--net-${role}`, '--net-session', session, '--net-no-stun', '--net-local-test',
    '--net-test-input', String(seed), ...extraOptions];
  if (fixedDelay) a.push('--net-delay', fixedDelay);
  if (checkEvery) a.push('--net-check-every', checkEvery);
  if (drift && role === 'guest') a.push('--net-test-drift', drift);
  if (quitGuestAt && role === 'guest') a.splice(a.indexOf('--frames'), 2); // runs until told to stop
  // (on a Mac, a universal player can be run as either of its halves)
  const [bin, argv] = archOf[role] ? ['arch', [`-${archOf[role]}`, player, ...a]] : [player, a];
  const child = spawn(bin, argv, { stdio: ['pipe', 'pipe', 'pipe', 'pipe'], env: { ...process.env, SDL_AUDIODRIVER: process.env.SDL_AUDIODRIVER || 'dummy' } });
  const p = { role, child, out: '', err: '', events: [], candidates: null, exit: null };
  child.stdout.on('data', (d) => (p.out += d));
  child.stderr.on('data', (d) => (p.err += d));
  let buf = '';
  child.stdio[3].on('data', (d) => {
    buf += d;
    let nl;
    while ((nl = buf.indexOf('\n')) >= 0) {
      const line = buf.slice(0, nl);
      buf = buf.slice(nl + 1);
      try {
        const ev = JSON.parse(line);
        p.events.push(ev);
        if (ev.type === 'candidates') p.candidates = ev.candidates;
        p.onEvent && p.onEvent(ev);
      } catch {
        log(`${role}: not JSON on fd 3: ${line}`);
      }
    }
  });
  child.stdin.on('error', () => {});
  p.done = new Promise((resolve) => child.on('exit', (code, signal) => resolve((p.exit = { code, signal }))));
  return p;
}

(async () => {
  const line = impaired ? await makeLine() : null;
  const host = start('host', 11);
  const guest = start('guest', 22);
  const tell = (p, list) => p.child.stdin.write(`peer ${list.join(' ')}\n`);
  // The app's part: once both have said where they can be reached, each gets
  // the other's addresses (through the bad line when there is one).
  const ready = () => {
    if (!host.candidates || !guest.candidates) return;
    if (line) {
      tell(host, [`127.0.0.1:${line.forGuest.address().port}`]);
      tell(guest, [`127.0.0.1:${line.forHost.address().port}`]);
    } else {
      tell(host, guest.candidates);
      tell(guest, host.candidates);
    }
  };
  host.onEvent = guest.onEvent = (ev) => ev.type === 'candidates' && ready();
  if (line) {
    // (the line needs to know where each player really is)
    const port = (p) => new Promise((r) => {
      const t = setInterval(() => p.candidates && (clearInterval(t), r(p.candidates.find((c) => c.startsWith('127.0.0.1:')))), 20);
    });
    const [h, g] = await Promise.all([port(host), port(guest)]);
    line.ends.host = { address: '127.0.0.1', port: Number(h.split(':')[1]) };
    line.ends.guest = { address: '127.0.0.1', port: Number(g.split(':')[1]) };
  }
  if (quitGuestAt) setTimeout(() => guest.child.kill('SIGTERM'), Number(quitGuestAt) * 1000);
  const timer = setTimeout(() => {
    log(`still running after ${timeout} s: stopping both`);
    host.child.kill('SIGKILL');
    guest.child.kill('SIGKILL');
  }, timeout * 1000);
  await Promise.all([host.done, guest.done]);
  clearTimeout(timer);
  if (line) {
    line.forHost.close();
    line.forGuest.close();
  }

  const ending = (p) => {
    const m = p.out.match(/\[net\] ended after frame (\d+), memory ([0-9a-f]+)/);
    return m ? { frame: Number(m[1]), memory: m[2] } : null;
  };
  const stats = (p) => (p.err.match(/\[net\] round trip.*$/m) || [''])[0];
  for (const p of [host, guest]) {
    log(`${p.role}: exit ${JSON.stringify(p.exit)}; ${JSON.stringify(ending(p))}`);
    log(`${p.role}: ${stats(p)}`);
    log(`${p.role}: events ${p.events.map((e) => e.type + (e.phase ? `:${e.phase}` : '') + (e.code ? `:${e.code}` : '')).join(' ')}`);
  }
  if (line) log(`line: ${line.stats.passed} packets passed, ${line.stats.dropped} dropped`);

  let ok;
  if (quitGuestAt) {
    // The host must notice that the guest left, and say so.
    const left = host.events.find((e) => e.type === 'error' && e.code === 'left');
    ok = guest.exit.code === 0 && Boolean(left) && host.exit.code === 5;
    log(ok ? 'PASS: the host was told its friend left' : 'FAIL: the host did not report that its friend left');
  } else {
    const h = ending(host);
    const g = ending(guest);
    ok = host.exit.code === 0 && guest.exit.code === 0 && h && g && h.frame === frames && g.frame === frames && h.memory === g.memory;
    if (drift) {
      const resynced = /took over the host's state/.test(guest.err) && /the friend took over the state/.test(host.err);
      if (!resynced) ok = false;
      log(resynced ? 'the guest drifted, the host noticed and the guest took over its state' : 'the drift was not repaired');
    }
    log(ok ? `PASS: both games ended after frame ${frames} in the same state` : 'FAIL: the two games did not end alike');
  }
  if (!ok || process.env.DL_NET_VERBOSE) {
    for (const p of [host, guest]) {
      console.log(`----- ${p.role} log (last lines)`);
      console.log(p.err.split('\n').filter((l) => !/^\[gl\]/.test(l)).slice(-40).join('\n'));
    }
  }
  fs.rmSync(work, { recursive: true, force: true });
  process.exit(ok ? 0 : 1);
})();
