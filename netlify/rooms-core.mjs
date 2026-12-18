// The Devious Licks room-code service: how two copies of the app find each
// other for an online game. (The game itself never passes through here: the
// two Macs talk directly. See player/netplay.h.)
//
//   POST   /api/rooms               host: { game, app, session, candidates } -> { code, session, token, expires }
//   GET    /api/rooms/:code         anyone with the code: what is being played, whether the room is open,
//                                   and the session the two players' packets carry
//                                   host (header X-Room-Token): + the guest's addresses once joined
//   POST   /api/rooms/:code/join    guest: { app, candidates } -> { session, game, host: { candidates } }
//   DELETE /api/rooms/:code         host (X-Room-Token): close the room
//
// A room holds the game's title and fingerprint, the app version and each
// side's network addresses (what a STUN server saw, and the Mac's own network
// addresses) for 15 minutes. Nothing else is kept.
//
// The request handling lives here, apart from Netlify, so the tests can run it
// with a stand-in store (test/rooms.test.js).

export const ROOM_MINUTES = 15;
const ALPHABET = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789'; // no 0/O, 1/I
const CODE_LENGTH = 6;
export const CODE = new RegExp(`^[${ALPHABET}]{${CODE_LENGTH}}$`);
const ADDRESS = /^(25[0-5]|2[0-4]\d|1?\d?\d)(\.(25[0-5]|2[0-4]\d|1?\d?\d)){3}:([1-9]\d{0,4})$/;

const json = (status, body) =>
  new Response(JSON.stringify(body), { status, headers: { 'content-type': 'application/json', 'cache-control': 'no-store' } });
const problem = (status, error, message) => json(status, { error, message });

function randomHex(bytes) {
  const b = new Uint8Array(bytes);
  crypto.getRandomValues(b);
  return [...b].map((x) => x.toString(16).padStart(2, '0')).join('');
}

function newCode() {
  const b = new Uint8Array(CODE_LENGTH);
  crypto.getRandomValues(b);
  return [...b].map((x) => ALPHABET[x % ALPHABET.length]).join('');
}

async function sha256(text) {
  const d = await crypto.subtle.digest('SHA-256', new TextEncoder().encode(text));
  return [...new Uint8Array(d)].map((x) => x.toString(16).padStart(2, '0')).join('');
}

// Only what the app sends, in the shapes it sends.
function cleanCandidates(list) {
  if (!Array.isArray(list)) return null;
  const out = [];
  for (const c of list) {
    if (typeof c !== 'string' || !ADDRESS.test(c)) continue;
    if (Number(c.split(':')[1]) > 65535 || out.includes(c)) continue;
    out.push(c);
    if (out.length === 12) break;
  }
  return out.length ? out : null;
}

function cleanText(v, max) {
  return typeof v === 'string' ? v.replace(/[\u0000-\u001f\u007f]/g, '').trim().slice(0, max) : '';
}

function cleanGame(g) {
  if (!g || typeof g !== 'object') return null;
  const hash = typeof g.hash === 'string' && /^[0-9a-f]{16,64}$/.test(g.hash) ? g.hash : null;
  const title = cleanText(g.title, 80);
  if (!hash || !title) return null;
  return { title, hash, cart: cleanText(g.cart, 4), core: cleanText(g.core, 24) };
}

const cleanApp = (v) => (typeof v === 'string' && /^\d{1,3}\.\d{1,3}\.\d{1,3}$/.test(v) ? v : null);

async function body(req) {
  const text = await req.text();
  if (text.length > 8192) return null;
  try {
    return JSON.parse(text);
  } catch {
    return null;
  }
}

async function load(store, code, now) {
  const entry = await store.getWithMetadata(code, { type: 'json', consistency: 'strong' });
  if (!entry || !entry.data) return null;
  if (entry.data.expires <= now) return { expired: true, etag: entry.etag };
  return { room: entry.data, etag: entry.etag };
}

// What the room says about itself to someone who only knows the code.
// (The code is what lets a friend in; the session only keeps stray packets out.)
const publicView = (room) => ({ code: room.code, game: room.game, app: room.app, session: room.session, open: !room.guest, expires: new Date(room.expires).toISOString() });

export async function handle(req, { store, now = Date.now() }) {
  const url = new URL(req.url);
  const parts = url.pathname.replace(/\/+$/, '').split('/').slice(3); // after /api/rooms
  const code = parts[0] ? parts[0].toUpperCase() : null;
  if (code && !CODE.test(code)) return problem(404, 'no-room', 'There is no room with that code.');

  // ----- open a room -----
  if (!code && req.method === 'POST') {
    const b = await body(req);
    const game = b && cleanGame(b.game);
    const candidates = b && cleanCandidates(b.candidates);
    const app = b && cleanApp(b.app);
    if (!game || !candidates || !app) return problem(400, 'bad-request', 'The request was not understood.');
    const token = randomHex(16);
    for (let attempt = 0; attempt < 8; attempt++) {
      const room = {
        v: 1, code: newCode(), created: now, expires: now + ROOM_MINUTES * 60000,
        session: typeof b.session === 'string' && /^[0-9a-f]{16}$/.test(b.session) ? b.session : randomHex(8),
        tokenHash: await sha256(token), game, app, host: { candidates }, guest: null,
      };
      const existing = await load(store, room.code, now);
      if (existing && !existing.expired) continue; // taken: another code
      const written = existing
        ? await store.setJSON(room.code, room, { onlyIfMatch: existing.etag })
        : await store.setJSON(room.code, room, { onlyIfNew: true });
      if (written && written.modified === false) continue;
      return json(201, { code: room.code, session: room.session, token, expires: new Date(room.expires).toISOString() });
    }
    return problem(503, 'busy', 'Could not find a free room code. Try again.');
  }
  if (!code) return problem(405, 'method', 'Not allowed.');

  const found = await load(store, code, now);
  if (!found || found.expired) return problem(404, 'no-room', 'There is no room with that code (rooms close after 15 minutes).');
  const { room, etag } = found;
  const token = req.headers.get('x-room-token') || '';
  const isHost = token && (await sha256(token)) === room.tokenHash;

  // ----- join -----
  if (parts[1] === 'join' && req.method === 'POST') {
    const b = await body(req);
    const candidates = b && cleanCandidates(b.candidates);
    const app = b && cleanApp(b.app);
    if (!candidates || !app) return problem(400, 'bad-request', 'The request was not understood.');
    if (room.guest) return problem(409, 'full', 'Someone has already joined this room.');
    const joined = { ...room, guest: { candidates, app, at: now } };
    const written = await store.setJSON(code, joined, { onlyIfMatch: etag });
    if (written && written.modified === false) return problem(409, 'full', 'Someone has already joined this room.');
    return json(200, { code, session: room.session, game: room.game, app: room.app, host: { candidates: room.host.candidates } });
  }
  if (parts.length > 1) return problem(404, 'no-room', 'Not found.');

  if (req.method === 'GET') {
    if (isHost) return json(200, { ...publicView(room), guest: room.guest ? { candidates: room.guest.candidates, app: room.guest.app } : null });
    return json(200, publicView(room));
  }
  if (req.method === 'DELETE') {
    if (!isHost) return problem(403, 'not-host', 'Only the host can close this room.');
    await store.delete(code);
    return json(200, { closed: true });
  }
  return problem(405, 'method', 'Not allowed.');
}

// Deletes rooms that have run out (the scheduled clean-up).
export async function sweep(store, now = Date.now()) {
  const { blobs } = await store.list();
  let removed = 0;
  for (const { key } of blobs) {
    const entry = await store.get(key, { type: 'json' });
    if (!entry || !entry.expires || entry.expires <= now - 60000) {
      await store.delete(key);
      removed++;
    }
  }
  return removed;
}
