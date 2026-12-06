'use strict';

/* ==================== 音乐数据 ==================== */
// 十二平均律：f = 440 × 2^((midi − 69) / 12)，A4 = 440 Hz
const A4_HZ = 440;
const midiToFreq = (midi) => A4_HZ * Math.pow(2, (midi - 69) / 12);

// 14 个琴键：8 个白键（C4–C5）+ 6 个黑键（C#4–C#5）
const NOTE_LIST = [
  { note: 'C4',  midi: 60, type: 'white', kb: 'A' },
  { note: 'C#4', midi: 61, type: 'black', kb: 'W' },
  { note: 'D4',  midi: 62, type: 'white', kb: 'S' },
  { note: 'D#4', midi: 63, type: 'black', kb: 'E' },
  { note: 'E4',  midi: 64, type: 'white', kb: 'D' },
  { note: 'F4',  midi: 65, type: 'white', kb: 'F' },
  { note: 'F#4', midi: 66, type: 'black', kb: 'T' },
  { note: 'G4',  midi: 67, type: 'white', kb: 'G' },
  { note: 'G#4', midi: 68, type: 'black', kb: 'Y' },
  { note: 'A4',  midi: 69, type: 'white', kb: 'H' },
  { note: 'A#4', midi: 70, type: 'black', kb: 'U' },
  { note: 'B4',  midi: 71, type: 'white', kb: 'J' },
  { note: 'C5',  midi: 72, type: 'white', kb: 'K' },
  { note: 'C#5', midi: 73, type: 'black', kb: 'O' },
];
const NOTE_BY_NAME = Object.fromEntries(NOTE_LIST.map((k) => [k.note, k]));

// 两个调式的音阶（首调唱名）：C 调 7 个音 + D 调 7 个音
const SCALES = {
  C: {
    name: 'C 调',
    notes: ['C4', 'D4', 'E4', 'F4', 'G4', 'A4', 'B4'],
    solfege: { C4: 'do', D4: 're', E4: 'mi', F4: 'fa', G4: 'sol', A4: 'la', B4: 'si' },
  },
  D: {
    name: 'D 调',
    notes: ['D4', 'E4', 'F#4', 'G4', 'A4', 'B4', 'C#5'],
    solfege: { D4: 'do', E4: 're', 'F#4': 'mi', G4: 'fa', A4: 'sol', B4: 'la', 'C#5': 'si' },
  },
};

// 黑键中心所在的“白键边界”位置（占琴键区宽度百分比，白键宽 = 100% / 8 = 12.5%）
const BLACK_POS = { 'C#4': 12.5, 'D#4': 25, 'F#4': 50, 'G#4': 62.5, 'A#4': 75, 'C#5': 100 };

// 电脑键盘按键 → 琴键
const CODE_TO_NOTE = {
  KeyA: 'C4', KeyW: 'C#4', KeyS: 'D4', KeyE: 'D#4', KeyD: 'E4',
  KeyF: 'F4', KeyT: 'F#4', KeyG: 'G4', KeyY: 'G#4', KeyH: 'A4',
  KeyU: 'A#4', KeyJ: 'B4', KeyK: 'C5', KeyO: 'C#5',
};

/* ==================== 琴键 DOM 构建 ==================== */
const keysArea = document.getElementById('keysArea');
const keyEls = new Map(); // note -> element

for (const info of NOTE_LIST) {
  const el = document.createElement('div');
  el.className = `key ${info.type}`;
  el.dataset.note = info.note;
  el.setAttribute('role', 'button');
  el.setAttribute('aria-label', `琴键 ${info.note}`);
  el.innerHTML =
    `<span class="kb-hint">${info.kb}</span>` +
    `<span class="note-name">${info.note}</span>` +
    `<span class="solfege"></span>`;
  keysArea.appendChild(el);
  keyEls.set(info.note, el);
}
for (const [note, pos] of Object.entries(BLACK_POS)) {
  keyEls.get(note).style.left = pos + '%';
}

/* ==================== 调式切换 ==================== */
let currentScale = 'C';
let accentColor = '';
let accentFaded = '';

function applyScale(name) {
  currentScale = name;
  document.body.dataset.scale = name;
  const scale = SCALES[name];

  document.querySelectorAll('.tuning-btn').forEach((btn) => {
    const active = btn.dataset.scale === name;
    btn.classList.toggle('active', active);
    btn.setAttribute('aria-selected', String(active));
  });

  // 点亮当前调式的琴键并标注唱名
  for (const [note, el] of keyEls) {
    const inScale = scale.notes.includes(note);
    el.classList.toggle('in-scale', inScale);
    el.querySelector('.solfege').textContent = inScale ? scale.solfege[note] : '';
  }

  // 缓存主题色，供频谱画布取色
  const cs = getComputedStyle(document.body);
  accentColor = cs.getPropertyValue('--accent').trim();
  accentFaded = cs.getPropertyValue('--accent-faded').trim();
  resizeVisualizer();
}

document.querySelectorAll('.tuning-btn').forEach((btn) => {
  btn.addEventListener('click', () => applyScale(btn.dataset.scale));
});

/* ==================== 音频引擎（Web Audio 加法合成钢琴音色） ==================== */
let audioCtx = null;
let masterGain = null;
let analyser = null;
let volumeLevel = 0.7;

function ensureAudio() {
  if (!audioCtx) {
    const AC = window.AudioContext || window.webkitAudioContext;
    audioCtx = new AC();

    masterGain = audioCtx.createGain();
    masterGain.gain.value = volumeLevel * volumeLevel * 0.9;

    // 压缩器：多音叠加时防止削波破音，保证发声清晰
    const comp = audioCtx.createDynamicsCompressor();
    comp.threshold.value = -16;
    comp.knee.value = 24;
    comp.ratio.value = 5;
    comp.attack.value = 0.003;
    comp.release.value = 0.25;

    analyser = audioCtx.createAnalyser();
    analyser.fftSize = 512;
    analyser.smoothingTimeConstant = 0.82;

    masterGain.connect(comp);
    comp.connect(analyser);
    analyser.connect(audioCtx.destination);
  }
  if (audioCtx.state === 'suspended') audioCtx.resume();
  return audioCtx;
}

// 每个音符 = 基频（三角波）+ 2/3/4 次谐波（正弦），音色饱满清晰
const PARTIALS = [
  { mult: 1, type: 'triangle', gain: 0.5 },
  { mult: 2, type: 'sine', gain: 0.22 },
  { mult: 3, type: 'sine', gain: 0.1 },
  { mult: 4, type: 'sine', gain: 0.05 },
];

const voices = new Map(); // note -> voice

// 释放一个声部：setTargetAtTime 指数淡出，避免爆音
function releaseVoice(v, rel) {
  if (v.stopped) return;
  v.stopped = true;
  const t = audioCtx.currentTime;
  const g = v.env.gain;
  g.cancelScheduledValues(t);
  g.setValueAtTime(Math.max(g.value, 0.0001), t);
  g.setTargetAtTime(0.0001, t, rel);
  const stopAt = t + rel * 6 + 0.1;
  for (const osc of v.oscs) osc.stop(stopAt);
  v.oscs[v.oscs.length - 1].onended = () => {
    for (const n of v.nodes) {
      try { n.disconnect(); } catch (_) { /* 已断开则忽略 */ }
    }
  };
}

function noteOn(note) {
  ensureAudio();

  // 同一键快速重触发：先极短淡出旧声部
  const old = voices.get(note);
  if (old) releaseVoice(old, 0.02);

  // 声部上限保护（超限时偷走最旧的声部）
  if (voices.size >= 12) {
    let oldest = null;
    for (const v of voices.values()) {
      if (!oldest || v.startedAt < oldest.startedAt) oldest = v;
    }
    if (oldest) {
      voices.delete(oldest.note);
      releaseVoice(oldest, 0.05);
    }
  }

  const info = NOTE_BY_NAME[note];
  const t = audioCtx.currentTime;
  const freq = midiToFreq(info.midi);

  const env = audioCtx.createGain();
  env.gain.value = 0;
  const filter = audioCtx.createBiquadFilter();
  filter.type = 'lowpass';
  filter.Q.value = 0.6;
  // 低通滤波随时间闭合：起音明亮，余音温润，模拟真实钢琴
  filter.frequency.setValueAtTime(Math.min(freq * 7, 9500), t);
  filter.frequency.exponentialRampToValueAtTime(Math.min(freq * 2.2, 3800), t + 1.4);
  env.connect(filter);
  filter.connect(masterGain);

  const oscs = [];
  const nodes = [env, filter];
  for (const p of PARTIALS) {
    const osc = audioCtx.createOscillator();
    osc.type = p.type;
    osc.frequency.value = freq * p.mult;
    const g = audioCtx.createGain();
    g.gain.value = p.gain;
    osc.connect(g);
    g.connect(env);
    osc.start(t);
    oscs.push(osc);
    nodes.push(g);
  }

  // 包络：5ms 快速起音 + 指数衰减余音（音越高余音越短，接近真实钢琴）
  const peak = 0.85;
  const decay = 3.6 - (info.midi - 60) * 0.045;
  env.gain.setValueAtTime(0, t);
  env.gain.linearRampToValueAtTime(peak, t + 0.005);
  env.gain.exponentialRampToValueAtTime(0.0008, t + decay);

  voices.set(note, { note, env, filter, oscs, nodes, startedAt: t, stopped: false });
  setKeyPressed(note, true);
  showNoteReadout(note);
}

function noteOff(note) {
  const v = voices.get(note);
  if (!v) return;
  voices.delete(note);
  releaseVoice(v, 0.09);
  setKeyPressed(note, false);
}

/* ==================== 按压状态（鼠标 / 触摸 / 键盘多来源管理） ==================== */
const heldBy = new Map();      // note -> Set(sourceId)
const sourceNotes = new Map(); // sourceId -> note

function setKeyPressed(note, on) {
  const el = keyEls.get(note);
  if (el) el.classList.toggle('pressed', on);
}

const noteReadout = document.getElementById('noteReadout');
function showNoteReadout(note) {
  const sol = SCALES[currentScale].solfege[note];
  noteReadout.textContent = sol ? `${note} · ${sol}` : note;
  noteReadout.classList.remove('pop');
  void noteReadout.offsetWidth; // 重新触发动画
  noteReadout.classList.add('pop');
}

function pressNote(note, src) {
  const prev = sourceNotes.get(src);
  if (prev === note) return;
  if (prev) {
    const set = heldBy.get(prev);
    if (set) {
      set.delete(src);
      if (set.size === 0) {
        heldBy.delete(prev);
        noteOff(prev);
      }
    }
  }
  sourceNotes.set(src, note);
  const set = heldBy.get(note) || new Set();
  set.add(src);
  heldBy.set(note, set);
  noteOn(note);
}

function releaseBySource(src) {
  const note = sourceNotes.get(src);
  if (!note) return;
  sourceNotes.delete(src);
  const set = heldBy.get(note);
  if (!set) return;
  set.delete(src);
  if (set.size === 0) {
    heldBy.delete(note);
    noteOff(note);
  }
}

function releaseAll() {
  for (const src of [...sourceNotes.keys()]) releaseBySource(src);
}

/* ==================== 输入绑定 ==================== */
// 鼠标 / 触摸：按下发声，按住滑动可滑奏
keysArea.addEventListener('pointerdown', (e) => {
  const keyEl = e.target.closest('.key');
  if (!keyEl) return;
  e.preventDefault();
  pressNote(keyEl.dataset.note, 'ptr:' + e.pointerId);
});
keysArea.addEventListener('pointermove', (e) => {
  const src = 'ptr:' + e.pointerId;
  if (!sourceNotes.has(src)) return;
  const hit = document.elementFromPoint(e.clientX, e.clientY);
  const keyEl = hit && hit.closest('.key');
  if (keyEl) pressNote(keyEl.dataset.note, src);
});
window.addEventListener('pointerup', (e) => releaseBySource('ptr:' + e.pointerId));
window.addEventListener('pointercancel', (e) => releaseBySource('ptr:' + e.pointerId));
keysArea.addEventListener('contextmenu', (e) => e.preventDefault());

// 电脑键盘演奏
window.addEventListener('keydown', (e) => {
  if (e.repeat || e.ctrlKey || e.metaKey || e.altKey) return;
  const note = CODE_TO_NOTE[e.code];
  if (!note) return;
  e.preventDefault();
  ensureAudio();
  pressNote(note, 'kb:' + e.code);
});
window.addEventListener('keyup', (e) => {
  const note = CODE_TO_NOTE[e.code];
  if (note) releaseBySource('kb:' + e.code);
});
window.addEventListener('blur', releaseAll);
document.addEventListener('visibilitychange', () => {
  if (document.hidden) releaseAll();
});

// 音量
const volumeInput = document.getElementById('volume');
volumeInput.addEventListener('input', () => {
  volumeLevel = volumeInput.value / 100;
  if (audioCtx) {
    masterGain.gain.setTargetAtTime(volumeLevel * volumeLevel * 0.9, audioCtx.currentTime, 0.02);
  }
});

/* ==================== 频谱律动 ==================== */
const canvas = document.getElementById('visualizer');
const vctx = canvas.getContext('2d');
const BAR_COUNT = 56;
let dpr = 1;
let vGrad = null;
let freqData = null;

function resizeVisualizer() {
  if (!canvas.clientWidth) return;
  dpr = window.devicePixelRatio || 1;
  canvas.width = Math.round(canvas.clientWidth * dpr);
  canvas.height = Math.round(canvas.clientHeight * dpr);
  vGrad = vctx.createLinearGradient(0, canvas.height, 0, 0);
  vGrad.addColorStop(0, accentColor || '#ffb454');
  vGrad.addColorStop(1, accentFaded || 'rgba(255,180,84,0.15)');
}
window.addEventListener('resize', resizeVisualizer);

function drawBars(now) {
  requestAnimationFrame(drawBars);
  const w = canvas.width;
  const h = canvas.height;
  if (!w || !h) return;
  vctx.clearRect(0, 0, w, h);

  if (analyser) {
    if (!freqData) freqData = new Uint8Array(analyser.frequencyBinCount);
    analyser.getByteFrequencyData(freqData);
  }

  const gap = 3 * dpr;
  const barW = (w - gap * (BAR_COUNT + 1)) / BAR_COUNT;
  vctx.fillStyle = vGrad || '#ffb454';
  for (let i = 0; i < BAR_COUNT; i++) {
    let level = 0;
    if (freqData) {
      // 低频段映射到多数谱柱，符合听感的能量分布
      const idx = Math.min(
        freqData.length - 1,
        Math.round(Math.pow(i / BAR_COUNT, 1.7) * freqData.length * 0.72)
      );
      level = freqData[idx] / 255;
    }
    // 静默时保留轻微呼吸感
    const idle = 0.055 + 0.05 * Math.sin(now / 640 + i * 0.55);
    const v = Math.max(level, idle);
    const bh = Math.max(3 * dpr, v * (h - 5 * dpr));
    const x = gap + i * (barW + gap);
    const y = h - 2.5 * dpr - bh;
    vctx.beginPath();
    if (vctx.roundRect) vctx.roundRect(x, y, barW, bh, barW / 2);
    else vctx.rect(x, y, barW, bh);
    vctx.fill();
  }
}

/* ==================== 初始化 ==================== */
window.addEventListener('error', (e) => {
  (window.__pageErrors = window.__pageErrors || []).push(String((e && e.message) || e));
});

applyScale('C');
resizeVisualizer();
requestAnimationFrame(drawBars);

// 供自动化测试使用的最小接口
window.PianoAPI = {
  pressNote,
  releaseBySource,
  state: () => ({
    ctxState: audioCtx ? audioCtx.state : 'none',
    activeVoices: voices.size,
    scale: currentScale,
  }),
  analyser: () => analyser,
};
