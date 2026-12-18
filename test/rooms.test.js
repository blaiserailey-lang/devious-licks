// The room-code service (netlify/rooms-core.mjs) with a stand-in for Netlify Blobs.
const test = require('node:test');
const assert = require('node:assert');

let core;
test.before(async () => {
  core = await import('../netlify/rooms-core.mjs');
});

function memoryStore() {
  const data = new Map(); // key -> { value, etag }
  let n = 0;
  return {
    data,
    async getWithMetadata(key) {
      const e = data.get(key);
      return e ? { data: JSON.parse(e.value), etag: e.etag, metadata: {} } : null;
    },
    async get(key) {
      const e = data.get(key);
      return e ? JSON.parse(e.value) : null;
    },
    async setJSON(key, value, { onlyIfNew, onlyIfMatch } = {}) {
      const e = data.get(key);
      if (onlyIfNew && e) return { modified: false };
      if (onlyIfMatch && (!e || e.etag !== onlyIfMatch)) return { modified: false };
      const etag = `"${++n}"`;
      data.set(key, { value: JSON.stringify(value), etag });
      return { modified: true, etag };
    },
    async delete(key) {
      data.delete(key);
    },
    async list() {
      return { blobs: [...data.keys()].map((key) => ({ key })) };
    },
  };
}

const BASE = 'https://devious-licks.netlify.app/api/rooms';
const call = async (store, method, path, body, headers = {}, now) => {
  const req = new Request(BASE + path, { method, headers: { 'content-type': 'application/json', ...headers }, body: body === undefined ? undefined : JSON.stringify(body) });
  const res = await core.handle(req, { store, now });
  return { status: res.status, body: await res.json() };
};
const GAME = { title: 'Arcade Football', hash: 'ab'.repeat(8), cart: 'NB', core: 'n64' };

test('a host opens a room, a guest joins it, the host learns where the guest is', async () => {
  const store = memoryStore();
  const open = await call(store, 'POST', '', { game: GAME, app: '0.5.0', session: '0123456789abcdef', candidates: ['203.0.113.5:50000', '192.168.1.20:50000'] });
  assert.strictEqual(open.status, 201);
  assert.match(open.body.code, core.CODE);
  assert.strictEqual(open.body.session, '0123456789abcdef');
  const { code, token } = open.body;

  // anyone with the code sees the game, but not the host's addresses
  const peek = await call(store, 'GET', `/${code.toLowerCase()}`);
  assert.strictEqual(peek.status, 200);
  assert.deepStrictEqual(peek.body.game, GAME);
  assert.strictEqual(peek.body.open, true);
  assert.strictEqual(peek.body.session, '0123456789abcdef');
  assert.strictEqual(JSON.stringify(peek.body).includes('203.0.113.5'), false);

  // the host polls: nobody yet
  let poll = await call(store, 'GET', `/${code}`, undefined, { 'x-room-token': token });
  assert.strictEqual(poll.body.guest, null);

  const join = await call(store, 'POST', `/${code}/join`, { app: '0.5.0', candidates: ['198.51.100.7:61000'] });
  assert.strictEqual(join.status, 200);
  assert.strictEqual(join.body.session, open.body.session);
  assert.deepStrictEqual(join.body.host.candidates, ['203.0.113.5:50000', '192.168.1.20:50000']);

  poll = await call(store, 'GET', `/${code}`, undefined, { 'x-room-token': token });
  assert.deepStrictEqual(poll.body.guest.candidates, ['198.51.100.7:61000']);
  assert.strictEqual(poll.body.open, false);

  // a second guest is turned away
  const again = await call(store, 'POST', `/${code}/join`, { app: '0.5.0', candidates: ['198.51.100.8:61000'] });
  assert.strictEqual(again.status, 409);

  // a wrong token sees no addresses and can't close the room
  poll = await call(store, 'GET', `/${code}`, undefined, { 'x-room-token': 'nope' });
  assert.strictEqual(poll.body.guest, undefined);
  assert.strictEqual((await call(store, 'DELETE', `/${code}`, undefined, { 'x-room-token': 'nope' })).status, 403);
  assert.strictEqual((await call(store, 'DELETE', `/${code}`, undefined, { 'x-room-token': token })).status, 200);
  assert.strictEqual((await call(store, 'GET', `/${code}`)).status, 404);
});

test('rooms run out after 15 minutes and are swept away', async () => {
  const store = memoryStore();
  const t0 = 1_800_000_000_000;
  const open = await call(store, 'POST', '', { game: GAME, app: '0.5.0', candidates: ['203.0.113.5:50000'] }, {}, t0);
  const later = t0 + 16 * 60000;
  assert.strictEqual((await call(store, 'GET', `/${open.body.code}`, undefined, {}, later)).status, 404);
  assert.strictEqual((await call(store, 'POST', `/${open.body.code}/join`, { app: '0.5.0', candidates: ['198.51.100.7:1'] }, {}, later)).status, 404);
  assert.strictEqual(await core.sweep(store, later), 1);
  assert.strictEqual(store.data.size, 0);
});

test('requests that are not what the app sends are refused', async () => {
  const store = memoryStore();
  const bad = [
    { game: GAME, app: '0.5.0', candidates: [] },
    { game: GAME, app: '0.5.0', candidates: ['not an address'] },
    { game: GAME, app: '0.5.0', candidates: ['999.1.1.1:5'] },
    { game: { ...GAME, hash: 'xyz' }, app: '0.5.0', candidates: ['203.0.113.5:1'] },
    { game: GAME, app: 'latest', candidates: ['203.0.113.5:1'] },
  ];
  for (const b of bad) assert.strictEqual((await call(store, 'POST', '', b)).status, 400, JSON.stringify(b));
  assert.strictEqual((await call(store, 'GET', '/!!')).status, 404);
  assert.strictEqual(store.data.size, 0);
  // control characters are stripped from the title
  const open = await call(store, 'POST', '', { game: { ...GAME, title: 'A\u0000B\nC' }, app: '0.5.0', candidates: ['203.0.113.5:1'] });
  assert.strictEqual(open.body.code && (await call(store, 'GET', `/${open.body.code}`)).body.game.title, 'ABC');
});
