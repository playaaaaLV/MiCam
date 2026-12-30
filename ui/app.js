'use strict';
const $ = id => document.getElementById(id);
const host = window.chrome?.webview;
const send = (cmd, data) => host?.postMessage({ cmd, ...data });
const body = document.body;

// ---------- video ----------

const CODECS = { 4: 'avc1.640033', 5: 'hev1.1.6.L153.B0' };
const canvas = $('video');

// Picture size from the SPS of an H.265 key frame. Without it the decoder takes every picture for 1280×720.
function hevcSize(data) {
  let at = 0;
  while (at < data.length - 6 && !(data[at] === 0 && data[at + 1] === 0 && data[at + 2] === 1 && (data[at + 3] >> 1 & 63) === 33)) at++;
  const bytes = [];
  for (let i = at + 5; i < data.length && bytes.length < 200; i++) {
    if (data[i] === 3 && data[i - 1] === 0 && data[i - 2] === 0) continue;  // emulation prevention
    bytes.push(data[i]);
  }
  let pos = 0;
  const bits = n => { let v = 0; while (n--) { v = v * 2 + (bytes[pos >> 3] >> (7 - (pos & 7)) & 1); pos++; } return v; };
  const ue = () => { let zeros = 0; while (zeros < 32 && !bits(1)) zeros++; return 2 ** zeros - 1 + bits(zeros); };
  bits(4);
  const layers = bits(3);
  pos += 1 + 96;  // nesting flag, general profile, tier and level
  const present = [];
  for (let i = 0; i < layers; i++) present.push([bits(1), bits(1)]);
  if (layers) pos += 2 * (8 - layers);
  for (const [profile, level] of present) pos += profile * 88 + level * 8;
  ue();
  const chroma = ue();
  if (chroma === 3) pos++;
  let width = ue(), height = ue();
  if (bits(1)) {
    const sx = chroma === 1 || chroma === 2 ? 2 : 1, sy = chroma === 1 ? 2 : 1;
    width -= sx * (ue() + ue());
    height -= sy * (ue() + ue());
  }
  return width >= 64 && height >= 64 && width <= 8192 && height <= 8192 ? { codedWidth: width, codedHeight: height } : {};
}
const paint = canvas.getContext('2d', { alpha: false, desynchronized: true });
let decoder = null, decoderCodec = 0, decoderWidth = 0, decoderHeight = 0, needKey = true, failures = 0, timestamp = 0;
let frame = null;  // decoded, not drawn yet
const count = { frames: 0, bytes: 0, sound: 'none' };

function draw() {
  if (!frame) return;
  if (canvas.width !== frame.displayWidth || canvas.height !== frame.displayHeight) {
    canvas.width = frame.displayWidth;
    canvas.height = frame.displayHeight;
  }
  paint.drawImage(frame, 0, 0);
  frame.close();
  frame = null;
  failures = 0;
  if (!body.classList.contains('playing') && state === 'live') {
    body.classList.add('picture', 'playing');
    seconds = 0;
  }
}

function closeDecoder() {
  if (decoder && decoder.state !== 'closed') decoder.close();
  decoder = null;
  needKey = true;
}

async function decoderFailed(error) {
  closeDecoder();
  send('log', { text: 'decoder: ' + error });
  if (++failures < 3) return;
  const { supported } = await VideoDecoder.isConfigSupported({ codec: CODECS[decoderCodec] });
  if (supported || decoderCodec !== 5) showNotice('The video cannot be shown', String(error));
  else showNotice('This PC cannot decode the video', 'The camera sends H.265. Install "HEVC Video Extensions" from the Microsoft Store.');
}

function onVideo(m, data) {
  count.frames++;
  count.bytes += data.length;
  const size = m.key && m.codec === 5 ? hevcSize(data) : null;
  if (decoder && (decoderCodec !== m.codec || size && (size.codedWidth !== decoderWidth || size.codedHeight !== decoderHeight))) closeDecoder();
  if (decoder && decoder.decodeQueueSize > 30) needKey = true;  // too far behind: go on from the next key frame
  if (needKey && !m.key) return;
  if (!decoder) {
    decoderCodec = m.codec;
    decoderWidth = size?.codedWidth;
    decoderHeight = size?.codedHeight;
    const mine = decoder = new VideoDecoder({
      output: f => {
        if (decoder !== mine) return f.close();
        if (frame) frame.close();
        else requestAnimationFrame(draw);
        frame = f;
      },
      error: e => { if (decoder === mine) decoderFailed(e); },
    });
    decoder.configure({ codec: CODECS[m.codec], optimizeForLatency: true, ...size });
  }
  needKey = false;
  // Not the camera's own time: that one is garbage until the camera has set its clock after a restart.
  timestamp = Math.max(timestamp + 1, Math.round(performance.now() * 1000));
  try {
    decoder.decode(new EncodedVideoChunk({ type: m.key ? 'key' : 'delta', timestamp, data }));
  } catch (e) {
    decoderFailed(e);
  }
}

// ---------- sound: G.711 ----------

const ALAW = new Float32Array(256), ULAW = new Float32Array(256);
for (let i = 0; i < 256; i++) {
  const a = i ^ 0x55, e = (a >> 4) & 7, q = a & 15;
  const s = e ? ((q << 4) + 0x108) << (e - 1) : (q << 4) + 8;
  ALAW[i] = (a & 0x80 ? s : -s) / 32768;
  const u = ~i & 255, t = ((((u & 15) << 3) + 0x84) << ((u >> 4) & 7)) - 0x84;
  ULAW[i] = (u & 0x80 ? -t : t) / 32768;
}
const audio = new AudioContext({ latencyHint: 'interactive' });
const gain = audio.createGain();
gain.connect(audio.destination);
let playAt = 0;

function onAudio(m, data) {
  if (audio.state !== 'running' || !data.length) return;
  count.sound = `${m.codec}/${m.rate}`;
  const table = m.codec === 1027 ? ALAW : ULAW;
  const buffer = audio.createBuffer(1, data.length, m.rate);
  const out = buffer.getChannelData(0);
  for (let i = 0; i < data.length; i++) out[i] = table[data[i]];
  const now = audio.currentTime;
  if (playAt > now + 0.6) return;             // sound has piled up: drop it to stay with the picture
  if (playAt < now) playAt = now + 0.12;      // a gap: build a small reserve again
  const node = audio.createBufferSource();
  node.buffer = buffer;
  node.connect(gain);
  node.start(playAt);
  playAt += buffer.duration;
}

let volume = 1, muted = false;
function applyVolume() {
  gain.gain.value = muted ? 0 : volume;
  $('volume').value = muted ? 0 : volume;
  body.classList.toggle('muted', muted);
}
function saveVolume() { applyVolume(); send('volume', { value: volume, muted }); }

// ---------- state ----------

let state = 'loading';
let action = null;

function showNotice(title, detail = '', label = '', run = null, busy = false) {
  body.classList.remove('playing');
  body.classList.toggle('busy', busy);
  $('title').textContent = title;
  $('detail').textContent = detail;
  $('action').textContent = label;
  action = run;
}

function onState(m) {
  state = body.dataset.state = m.state;
  if (m.state !== 'live') closeDecoder();
  if (!['live', 'connecting', 'reconnecting'].includes(m.state)) body.classList.remove('picture');
  $('stats').textContent = '';
  switch (m.state) {
    case 'loading': return showNotice('Looking for cameras', '', '', null, true);
    case 'signedout': return showNotice('Connect your cameras', m.detail || 'Sign in with the Xiaomi account your cameras are added to.', 'Connect', () => send('signIn'));
    case 'nocameras': return showNotice('No cameras in this account', 'Add the camera in the Mi Home app, then look again.', 'Look again', () => send('reload'));
    case 'error': return showNotice('Something went wrong', m.detail, 'Try again', () => send('reload'));
    case 'connecting': return showNotice('Connecting', '', '', null, true);
    case 'reconnecting': return showNotice('Reconnecting', m.detail, 'Try now', () => send('retry'), true);
    case 'off': return showNotice('The camera is off', '', 'Turn on', () => { showNotice('Turning on', '', '', null, true); send('power', { on: true }); });
    case 'live': return showNotice('Connecting', '', '', null, true);  // until the first picture is drawn
  }
}

function onCameras(m) {
  body.classList.toggle('cameras', m.list.length > 0);
  const select = $('camera');
  select.replaceChildren(...m.list.map(c => new Option(c.name, c.did, false, c.did === m.current)));
  select.disabled = m.list.length < 2;
}

let ring = null;
host?.addEventListener('sharedbufferreceived', e => { ring = e.getBuffer(); });
host?.addEventListener('message', e => {
  const m = e.data;
  switch (m.t) {
    case 'media': {
      if (!ring) return;
      const data = new Uint8Array(ring, m.at, m.size).slice();
      if (m.codec in CODECS) onVideo(m, data);
      else if (m.codec === 1027 || m.codec === 1026) onAudio(m, data);
      break;
    }
    case 'state': return onState(m);
    case 'cameras': return onCameras(m);
    case 'settings':
      $('quality').value = m.quality;
      volume = m.volume;
      muted = m.muted;
      return applyVolume();
    case 'mode':
      turn(0);
      body.classList.toggle('full', m.fullscreen);
      return void body.classList.toggle('pip', m.pip);
  }
});

let seconds = 0;  // of the picture shown since it appeared
setInterval(() => {
  if (body.classList.contains('playing')) {
    $('stats').textContent = `${canvas.width}×${canvas.height} · ${count.frames} fps · ${(count.bytes * 8 / 1e6).toFixed(1)} Mbit/s`;
    if (++seconds === 2 || seconds === 15) send('log', { text: `picture ${$('stats').textContent}; sound ${count.sound}, reserve ${(playAt - audio.currentTime).toFixed(2)} s` });
  }
  count.frames = count.bytes = 0;
}, 1000);

// ---------- controls ----------

$('action').onclick = () => action?.();
$('cancel').onclick = () => send('cancelSignIn');
$('camera').onchange = e => send('select', { did: e.target.value });
$('quality').onchange = e => send('quality', { value: +e.target.value });
$('power').onclick = () => { showNotice('Turning off', '', '', null, true); send('power', { on: false }); };
$('full').onclick = () => send('fullscreen');
$('signout').onclick = () => send('signOut');
$('mute').onclick = () => { muted = !muted; if (!muted && !volume) volume = 1; saveVolume(); };
$('volume').oninput = e => { volume = +e.target.value; muted = !volume; applyVolume(); };
$('volume').onchange = saveVolume;
canvas.ondblclick = () => send('fullscreen');
$('pip').onclick = () => send('pip', { on: true });
$('mini-exit').onclick = () => send('pip', { on: false });
$('mini-mute').onclick = () => $('mute').click();

// Picture in picture: Windows itself moves and sizes the window, told where it was taken (HTCAPTION, HTLEFT and so on).
addEventListener('mousedown', e => {
  if (e.button !== 0 || !body.classList.contains('pip') || e.target.closest('button')) return;
  e.preventDefault();
  send('drag', { hit: +(e.target.dataset.hit ?? 2) });
});
document.documentElement.addEventListener('mouseleave', () => { if (body.classList.contains('pip')) body.classList.add('idle'); });

// Turning: the camera makes one step per command, so holding a button or an arrow key repeats it.
const STEP_MS = 400;
const ARROWS = { ArrowLeft: 1, ArrowRight: 2, ArrowUp: 3, ArrowDown: 4 };
let turning = 0, turnTimer = 0;
function turn(to) {
  if (to === turning) return;
  clearInterval(turnTimer);
  turning = to;
  for (const b of document.querySelectorAll('#pad button')) b.classList.toggle('on', +b.dataset.to === to);
  if (!to) return;
  const step = () => body.classList.contains('playing') ? send('move', { to }) : turn(0);
  step();
  turnTimer = setInterval(step, STEP_MS);
}
for (const b of document.querySelectorAll('#pad button')) {
  b.onpointerdown = e => { if (e.button === 0) { b.setPointerCapture(e.pointerId); turn(+b.dataset.to); } };
  b.onpointerup = b.onpointercancel = b.onlostpointercapture = () => turn(0);
  b.onkeydown = e => { if (e.code === 'Enter' || e.code === 'Space') turn(+b.dataset.to); };
  b.onkeyup = e => { if (e.code === 'Enter' || e.code === 'Space') turn(0); };
}
addEventListener('keydown', e => {
  if (!(e.code in ARROWS) || e.ctrlKey || e.altKey || ['SELECT', 'INPUT'].includes(e.target.tagName)) return;
  e.preventDefault();
  if (body.classList.contains('playing')) turn(ARROWS[e.code]);
});
addEventListener('keyup', e => { if (ARROWS[e.code] === turning) turn(0); });
addEventListener('blur', () => turn(0));

addEventListener('keydown', e => {
  if (e.repeat || e.ctrlKey || e.altKey || e.target.tagName === 'SELECT') return;
  if (e.code === 'KeyF' || e.code === 'F11') send('fullscreen');
  else if (e.code === 'Escape' && body.classList.contains('full')) send('exitFullscreen');
  else if (e.code === 'KeyP' || e.code === 'Escape' && body.classList.contains('pip')) send('pip', { on: !body.classList.contains('pip') });
  else if (e.code === 'KeyM') $('mute').click();
});

let idle = 0;
function active() {
  body.classList.remove('idle');
  clearTimeout(idle);
  idle = setTimeout(() => { if (!$('bar').matches(':hover, :focus-within') && !$('pad').matches(':hover')) body.classList.add('idle'); }, 2500);
}
for (const type of ['mousemove', 'mousedown', 'keydown']) addEventListener(type, active);
active();

send('ready');
