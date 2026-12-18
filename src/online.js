// Online play, the library app's part: finding the friend through the
// room-code service and passing addresses to the built-in N64 player, which
// does the rest (player/netplay.h).
//
// Hosting: the player starts and says where it can be reached; the app opens
// a room with those addresses and shows its code; once a friend joins, their
// addresses go to the player and the two players connect.
// Joining: the app looks the code up, finds the same game file in this Mac's
// library (by its SHA-256), starts the player, and joins the room with the
// player's addresses; the host's addresses go to the player.
//
// The game file itself never leaves the Mac: each player plays their own copy.
const crypto = require('crypto');

const SERVICE = 'https://devious-licks.netlify.app/api/rooms';
const POLL_SECONDS = 2;
const CODE = /^[ABCDEFGHJKLMNPQRSTUVWXYZ23456789]{6}$/;

// What the player's error codes mean to a person (its own message is used otherwise).
const FRIENDLY = {
  left: 'Your friend left the game.',
  lost: 'The connection to your friend dropped.',
};

class Online {
  // send(state): tells the library window. launch(game, role, session, handlers) starts the
  // player and returns its process (or throws). games(): every game on this Mac, with sha256.
  // fetch: (url, init) => Response. version: this app's version.
  constructor({ send, launch, games, fetch, version, service = SERVICE }) {
    Object.assign(this, { send, launch, games, fetch, version, service });
    this.state = { phase: 'idle' };
    this.run = 0; // each host/join is a run; stale callbacks of an earlier one are ignored
  }

  view() {
    return { ...this.state };
  }

  set(changes, run) {
    if (run !== undefined && run !== this.run) return;
    this.state = { ...this.state, ...changes };
    this.send(this.view());
  }

  busy() {
    return !['idle', 'ended', 'error'].includes(this.state.phase);
  }

  async api(method, path, body, token) {
    const headers = { 'content-type': 'application/json' };
    if (token) headers['x-room-token'] = token;
    let res;
    try {
      res = await this.fetch(`${this.service}${path}`, { method, headers, body: body ? JSON.stringify(body) : undefined });
    } catch {
      throw new Error("Can't reach the Devious Licks room service. Check your internet connection.");
    }
    let data = {};
    try {
      data = await res.json();
    } catch {
      data = {};
    }
    if (!res.ok) {
      const err = new Error(data.message || `The room service answered ${res.status}.`);
      err.code = data.error;
      throw err;
    }
    return data;
  }

  // ----- hosting -----
  async host(gameId) {
    if (this.busy()) throw new Error('An online game is already being set up. Cancel it first.');
    const game = this.games().find((g) => g.id === gameId);
    if (!game) throw new Error('That game is no longer in the library.');
    const run = ++this.run;
    const session = crypto.randomBytes(8).toString('hex');
    this.state = { phase: 'starting', role: 'host', game: { id: game.id, title: game.title } };
    this.send(this.view());
    this.start(game, 'host', session, run, async (candidates) => {
      const room = await this.api('POST', '', {
        game: { title: game.title, hash: game.sha256, cart: game.cart || '', core: game.core },
        app: this.version,
        session,
        candidates,
      });
      if (run !== this.run) return this.api('DELETE', `/${room.code}`, null, room.token).catch(() => {});
      this.room = room;
      this.set({ phase: 'waiting', code: room.code, expires: room.expires }, run);
      this.poll(run);
    });
  }

  poll(run) {
    const room = this.room;
    const tick = async () => {
      if (run !== this.run || this.state.phase !== 'waiting') return;
      try {
        const info = await this.api('GET', `/${room.code}`, null, room.token);
        if (run !== this.run || this.state.phase !== 'waiting') return;
        if (info.guest && info.guest.candidates) {
          this.tell(`peer ${info.guest.candidates.join(' ')}`);
          this.set({ phase: 'connecting' }, run);
          return;
        }
      } catch (err) {
        if (err.code === 'no-room') return this.fail(run, 'Nobody joined within 15 minutes, so the room closed. Host again to get a new code.');
        // (a blip: try again at the next tick)
      }
      this.timer = setTimeout(tick, POLL_SECONDS * 1000);
    };
    this.timer = setTimeout(tick, POLL_SECONDS * 1000);
  }

  // ----- joining -----
  async join(code) {
    if (this.busy()) throw new Error('An online game is already being set up. Cancel it first.');
    code = String(code || '').toUpperCase().replace(/[^A-Z0-9]/g, '');
    if (!CODE.test(code)) throw new Error('A room code is 6 letters and numbers, like K7QX2M.');
    const run = ++this.run;
    this.state = { phase: 'looking', role: 'guest', code };
    this.send(this.view());
    let room;
    try {
      room = await this.api('GET', `/${code}`);
    } catch (err) {
      return this.fail(run, err.message);
    }
    if (!room.open) return this.fail(run, 'Someone has already joined that room.');
    const game = this.games().find((g) => g.sha256 === room.game.hash);
    if (!game) {
      return this.fail(run, `To join, you need the very same game file as your friend: "${room.game.title}". Add it with Load ROM, then join again.`);
    }
    this.set({ phase: 'starting', game: { id: game.id, title: game.title } }, run);
    this.start(game, 'guest', room.session, run, async (candidates) => {
      const joined = await this.api('POST', `/${code}/join`, { app: this.version, candidates });
      if (run !== this.run) return;
      this.tell(`peer ${joined.host.candidates.join(' ')}`);
      this.set({ phase: 'connecting' }, run);
    });
  }

  // ----- the player -----
  start(game, role, session, run, onCandidates) {
    let failedWith = null;
    const handlers = {
      event: (ev) => {
        if (run !== this.run) return;
        if (ev.type === 'candidates') {
          if (!Array.isArray(ev.candidates) || !ev.candidates.length) return this.fail(run, "Couldn't find this Mac's network address.");
          Promise.resolve()
            .then(() => onCandidates(ev.candidates))
            .catch((err) => this.fail(run, err.message));
        } else if (ev.type === 'connected') {
          this.set({ phase: 'playing', rtt: ev.rtt, delay: ev.delay }, run);
          this.closeRoom();
        } else if (ev.type === 'status' && ev.phase === 'resync') this.set({ resyncing: true }, run);
        else if (ev.type === 'status' && ev.phase === 'playing') this.set({ resyncing: false }, run);
        else if (ev.type === 'error') {
          failedWith = ev.code === 'cancelled' ? null : FRIENDLY[ev.code] || ev.message || 'Online play stopped.';
          if (failedWith) this.fail(run, failedWith);
        }
      },
      exit: (code) => {
        if (run !== this.run) return;
        this.child = null;
        this.closeRoom();
        if (this.state.phase === 'error') return;
        if (code && !failedWith) return this.fail(run, `The game stopped unexpectedly (code ${code}).`);
        this.set({ phase: 'ended', message: this.state.phase === 'playing' ? 'The online game is over.' : 'Online play was cancelled.' }, run);
      },
    };
    try {
      this.child = this.launch(game, role, session, handlers);
    } catch (err) {
      this.fail(run, (err && err.message) || String(err));
    }
  }

  tell(line) {
    try {
      if (this.child && this.child.stdin && !this.child.stdin.destroyed) this.child.stdin.write(`${line}\n`);
    } catch {
      // the player is gone: its exit says so
    }
  }

  closeRoom() {
    clearTimeout(this.timer);
    const room = this.room;
    this.room = null;
    if (room) this.api('DELETE', `/${room.code}`, null, room.token).catch(() => {});
  }

  fail(run, message) {
    if (run !== this.run) return;
    this.closeRoom();
    if (this.child) {
      this.tell('cancel');
      const child = this.child;
      setTimeout(() => child.exitCode === null && child.kill('SIGTERM'), 1500);
    }
    this.set({ phase: 'error', message }, run);
  }

  cancel() {
    const run = this.run;
    this.closeRoom();
    if (this.child) {
      this.tell('cancel');
      const child = this.child;
      setTimeout(() => child.exitCode === null && child.kill('SIGTERM'), 1500);
    }
    if (this.busy()) this.set({ phase: 'ended', message: 'Online play was cancelled.' }, run);
    this.run++;
    return this.view();
  }
}

module.exports = { Online, SERVICE };
