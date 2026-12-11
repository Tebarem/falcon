// Dronefall's screens. The game (Scripts/Screens.cs) sends two messages:
//   {type: "state", state: "title" | "play" | "choose" | "paused" | "down" | "won", choices, time, level, kills}
//   {type: "hud", hp, max, xp, need, level, time, kills, dash, slots: [[upgrade, level], ...]}   ten times a second
// and gets back {type: "start"}, {type: "restart"}, {type: "resume"} and {type: "pick", index}.
// Keys are the game's business (they work in the editor too, where the mouse belongs to the view).
'use strict';

const WEAPONS = 4;  // upgrades 0..3 are weapons, the rest passives
const NAMES = ['Bolt', 'Orbit Saws', 'Arc', 'Pulse', 'Thrusters', 'Plating', 'Magnet', 'Overclock', 'Amplifier'];
// One drawing per upgrade, on a 24 x 24 grid.
const ICONS = [
  '<path d="M4 12h11M12 7l6 5-6 5" fill="none" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/>',
  '<circle cx="12" cy="12" r="5" fill="none" stroke-width="2.2"/><path d="M12 3v3M12 18v3M3 12h3M18 12h3M5.6 5.6l2.2 2.2M16.2 16.2l2.2 2.2M5.6 18.4l2.2-2.2M16.2 7.8l2.2-2.2" stroke-width="2.2" stroke-linecap="round"/>',
  '<path d="M13 2 6 13h5l-2 9 8-12h-5z" stroke="none"/>',
  '<circle cx="12" cy="12" r="3" stroke="none"/><circle cx="12" cy="12" r="6.5" fill="none" stroke-width="1.8"/><circle cx="12" cy="12" r="10" fill="none" stroke-width="1.2"/>',
  '<path d="M5 6l6 6-6 6M12 6l6 6-6 6" fill="none" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/>',
  '<path d="M12 3l8 3v6c0 5-3.5 8-8 9-4.5-1-8-4-8-9V6z" fill="none" stroke-width="2.2" stroke-linejoin="round"/>',
  '<path d="M6 4v8a6 6 0 0012 0V4M6 8h4M14 8h4" fill="none" stroke-width="2.4" stroke-linecap="round"/>',
  '<circle cx="12" cy="13" r="8" fill="none" stroke-width="2.2"/><path d="M12 13V8M12 13l4 2M9 2h6" fill="none" stroke-width="2.2" stroke-linecap="round"/>',
  '<path d="M12 4v16M4 12h16" stroke-width="3" stroke-linecap="round"/>',
];

function icon(upgrade) {
  const colour = upgrade < WEAPONS ? '#35e6ff' : '#a6ff4d';
  return `<svg viewBox="0 0 24 24" fill="${colour}" stroke="${colour}" aria-hidden="true">${ICONS[upgrade] || ''}</svg>`;
}

function send(message) {
  FalconUi.send(JSON.stringify(message));
}

const last = {};
function setText(id, text) {
  if (last[id] !== text) {
    last[id] = text;
    document.getElementById(id).textContent = text;  // (unchanged: no repaint)
  }
}

function clock(seconds) {
  return `${Math.floor(seconds / 60)}:${String(seconds % 60).padStart(2, '0')}`;
}

function onHud(m) {
  setText('level', String(m.level));
  setText('clock', clock(m.time));
  setText('kills', String(m.kills));
  if (last.hp !== undefined && m.hp < last.hp) {
    const hurt = document.getElementById('hurt');
    hurt.classList.add('on');
    setTimeout(() => hurt.classList.remove('on'), 90);
  }
  last.hp = m.hp;
  setText('health', String(m.hp));
  setText('health-max', `/ ${m.max}`);
  document.getElementById('health-fill').style.width = `${Math.max(0, Math.min(100, m.hp * 100 / m.max))}%`;
  document.querySelector('.health').classList.toggle('low', m.hp * 3 < m.max);
  document.getElementById('xp-fill').style.width = `${Math.min(100, m.xp * 100 / m.need)}%`;
  document.getElementById('boss').classList.toggle('on', m.boss >= 0);
  document.getElementById('boss-fill').style.width = `${Math.max(0, m.boss)}%`;
  document.getElementById('dash-fill').style.width = `${m.dash}%`;
  document.getElementById('dash').classList.toggle('ready', m.dash >= 100);
  const slots = JSON.stringify(m.slots);
  if (last.slots !== slots) {
    last.slots = slots;
    document.getElementById('slots').innerHTML = m.slots.map(([upgrade, level]) => {
      const pips = [1, 2, 3, 4, 5].map(n => `<i class="${n <= level ? 'on' : ''}"></i>`).join('');
      return `<div class="slot ${upgrade < WEAPONS ? 'weapon' : 'passive'}" title="${NAMES[upgrade]}">${icon(upgrade)}<div class="pips">${pips}</div></div>`;
    }).join('');
  }
}

function onState(m) {
  document.body.dataset.state = m.state;
  // A screen with buttons takes the pointer; the fight gives it back to the game.
  send({ type: 'ui.input', pointer: m.state !== 'play' });
  if (m.state === 'choose') {
    document.getElementById('cards').innerHTML = m.choices.map((c, index) => `
      <div class="card ${c.level === 1 ? 'new' : ''}" data-index="${index}">
        ${icon(c.id)}
        <div class="name">${NAMES[c.id]}</div>
        <div class="rank">${c.level === 1 ? 'NEW' : `LEVEL ${c.level}`}</div>
        <div class="text">${c.text}</div>
        <div class="key"><kbd>${index + 1}</kbd></div>
      </div>`).join('');
  }
  if (m.state === 'down' || m.state === 'won') {
    setText('over-title', m.state === 'won' ? 'ARENA HELD' : 'DOWN');
    setText('over-time', clock(m.time));
    setText('over-level', String(m.level));
    setText('over-kills', String(m.kills));
  }
}

FalconUi.onMessage = json => {
  const parsed = JSON.parse(json);
  // (several messages can arrive together as one ui.batch)
  for (const m of parsed.type === 'ui.batch' ? parsed.messages : [parsed]) {
    if (m.type === 'hud') onHud(m);
    else if (m.type === 'state') onState(m);
  }
};

document.getElementById('start').addEventListener('click', () => send({ type: 'start' }));
document.getElementById('restart').addEventListener('click', () => send({ type: 'restart' }));
document.getElementById('resume').addEventListener('click', () => send({ type: 'resume' }));
document.getElementById('cards').addEventListener('click', event => {
  const card = event.target.closest('.card');
  if (card) send({ type: 'pick', index: Number(card.dataset.index) });
});

send({ type: 'ready' });
