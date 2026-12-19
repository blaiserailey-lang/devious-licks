// The Friends screen: hosting and joining an online game. The work happens
// in the app (src/online.js) and the player; this only shows where it is.
const $ = (id) => document.getElementById(id);
const api = window.library.online;

const PHASES = {
  looking: 'Looking up the room…',
  starting: 'Starting the game…',
  waiting: 'Waiting for your friend',
  connecting: 'Connecting to your friend…',
  playing: 'Playing online',
  ended: 'Online game over',
  error: 'Online play stopped',
};

let state = { phase: 'idle' };
let games = [];

function result(text) {
  $('online-result').textContent = text || '';
}

function show(s) {
  state = s || { phase: 'idle' };
  if (state.refused) result(state.refused);
  const active = !['idle', 'ended', 'error'].includes(state.phase);
  const session = $('online-session');
  const hadFocus = session.contains(document.activeElement) || $('online-start').contains(document.activeElement);
  $('online-start').hidden = active;
  session.hidden = !active && !(state.phase === 'error' || state.phase === 'ended');
  $('online-phase').textContent = PHASES[state.phase] || '';
  const showCode = state.role === 'host' && state.code && ['waiting', 'connecting'].includes(state.phase);
  $('online-show-code').hidden = !showCode;
  $('online-show-code').textContent = showCode ? state.code : '';
  $('online-copy').hidden = !showCode || state.phase !== 'waiting';
  const title = state.game ? state.game.title : 'the game';
  let text = '';
  if (state.phase === 'waiting') text = `Send this code to your friend. They open Friends in Devious Licks, type it under "Join a friend", and need the same file of ${title}. The code works for 15 minutes.`;
  else if (state.phase === 'starting') text = `${title} opens in its own window.`;
  else if (state.phase === 'connecting') text = 'Reaching your friend\u2019s Mac directly. This takes a few seconds.';
  else if (state.phase === 'playing') {
    text = `${title} is running in its own window. You are player ${state.role === 'host' ? 1 : 2}.`;
    if (state.rtt !== undefined) text += ` Connection: ${Math.round(state.rtt)} ms there and back, presses take effect ${state.delay} frame${state.delay === 1 ? '' : 's'} later on both Macs.`;
    if (state.resyncing) text += ' Putting the two games back in step…';
  } else if (state.phase === 'error' || state.phase === 'ended') text = state.message || '';
  $('online-text').textContent = text;
  $('online-cancel').querySelector('span').textContent = active ? 'Cancel' : 'OK';
  $('online-cancel').hidden = state.phase === 'playing';
  // The keys follow the rows that are showing.
  if (hadFocus && document.activeElement && document.activeElement.offsetParent === null) {
    const first = [...document.querySelectorAll('[data-view="friends"] [data-nav]')].find((el) => el.offsetParent !== null);
    if (first) first.focus({ preventScroll: true });
  }
}

function listGames() {
  const box = $('online-games');
  box.replaceChildren();
  for (const g of games) {
    const b = document.createElement('button');
    b.className = 'dn-row';
    b.type = 'button';
    b.dataset.nav = '';
    b.title = `Host ${g.title} and get a code for your friend`;
    const label = document.createElement('span');
    label.textContent = `Host ${g.title}`;
    b.append(label);
    b.addEventListener('click', async () => {
      result('');
      show(await api.host(g.id));
    });
    box.append(b);
  }
  $('online-none').hidden = games.length > 0;
}

async function reload() {
  const s = await api.get();
  games = s.games || [];
  listGames();
  show(s);
}

async function join() {
  const code = $('online-code').value.trim();
  if (!code) {
    result('Type the code your friend gave you.');
    $('online-code').focus();
    return;
  }
  result('');
  show(await api.join(code));
}

export function startOnline() {
  if (!api) return;
  api.onState(show);
  $('online-join').addEventListener('click', join);
  // The code field takes letters, so the screen's keys need a way out of it:
  // Escape goes back home, Up and Down move to the row above or below.
  $('online-code').addEventListener('keydown', (e) => {
    if (e.key === 'Enter') {
      e.preventDefault();
      join();
    } else if (e.key === 'Escape') {
      e.preventDefault();
      e.target.blur();
      document.querySelector('[data-view="friends"] .dn-back').click();
    } else if (e.key === 'ArrowUp' || e.key === 'ArrowDown') {
      e.preventDefault();
      const rows = [...document.querySelectorAll('[data-view="friends"] [data-nav]')].filter((el) => el.offsetParent !== null);
      const next = rows[rows.indexOf(e.target) + (e.key === 'ArrowDown' ? 1 : -1)];
      if (next) next.focus();
    }
  });
  $('online-code').addEventListener('input', () => {
    const el = $('online-code');
    const clean = el.value.toUpperCase().replace(/[^A-Z0-9]/g, '').slice(0, 6);
    if (clean !== el.value) el.value = clean;
  });
  $('online-copy').addEventListener('click', async () => {
    await api.copy();
    result('Code copied.');
  });
  $('online-cancel').addEventListener('click', async () => {
    result('');
    const s = await api.cancel();
    show(s.phase === 'error' || s.phase === 'ended' ? { phase: 'idle' } : s);
  });
  // Whenever Friends comes into view: the games that can be hosted now.
  const panel = document.querySelector('[data-view="friends"]');
  new MutationObserver(() => !panel.hidden && reload()).observe(panel, { attributes: true, attributeFilter: ['hidden'] });
  reload();
}
