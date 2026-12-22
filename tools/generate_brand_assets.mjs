// Generates the official Weft brand kit (true-transparency vector SVGs and high-DPI transparent PNGs)
// from the exact geometry of examples/logo/weft-logo.js.
//
// Unlike the animated web page (which paints background-colored bands under crossing threads),
// every crossing gap here is true transparent negative space with zero masks or filters, so every
// SVG and PNG composites cleanly over arbitrary game splash screens, gradients, and video frames.
//
// Usage:
//   node tools/generate_brand_assets.mjs [output directory, assets/brand] [chrome.exe]
import {spawn} from 'node:child_process';
import {existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join, resolve} from 'node:path';
import {fileURLToPath} from 'node:url';

const repo = resolve(fileURLToPath(new URL('..', import.meta.url)));
const outDir = resolve(process.argv[2] ?? resolve(repo, 'assets/brand'));
const executable = process.argv[3] ?? 'C:/Program Files/Google/Chrome/Application/chrome.exe';

// Exact design parameters from examples/logo/weft-logo.js.
const scale = 2;
const thread = 12;
const r = thread / 2; // 6
const band = 3;
const half = r + band; // 9
const pitch = 28;
const reach = 14;
const markX = 20 + reach + r; // 40
const markY = 20 + reach + r; // 40
const span = 2 * pitch + 2 * reach; // 84
const height = 44;
const base = markY + pitch + height / 2; // 90
const wX = markX + 2 * pitch + reach + r + 30; // 146
const eX = wX + 50 + 18; // 214
const fx = eX + height + 24; // 282
const tx = fx + 42; // 324
const hook = 14;
const cross = base - height; // 46
const lockupWidth = tx + hook + 6 + r + 20; // 370 -> 740px
const lockupHeight = Math.max(markY - reach + span, base) + r + 20; // 136 -> 272px
const markSize = (markX - reach + span) + r + 20; // 136 -> 272px

const u = (v) => {
  const s = (v * scale).toFixed(2);
  return s.endsWith('.00') ? s.slice(0, -3) : s.replace(/(\.\d)0$/, '$1');
};

// Exact filled horizontal capsule/bar centered at y, spanning [x1, x2], with independent round/butt caps.
function hBar(x1, x2, y, capL, capR) {
  const parts = [`M ${u(x1)} ${u(y - r)}`, `L ${u(x2)} ${u(y - r)}`];
  if (capR === 'round') {
    parts.push(`A ${u(r)} ${u(r)} 0 0 1 ${u(x2)} ${u(y + r)}`);
  } else {
    parts.push(`L ${u(x2)} ${u(y + r)}`);
  }
  parts.push(`L ${u(x1)} ${u(y + r)}`);
  if (capL === 'round') {
    parts.push(`A ${u(r)} ${u(r)} 0 0 1 ${u(x1)} ${u(y - r)}`);
  }
  parts.push('Z');
  return parts.join(' ');
}

// Exact filled vertical capsule/bar centered at x, spanning [y1, y2], with independent round/butt caps.
function vBar(x, y1, y2, capT, capB) {
  const parts = [`M ${u(x + r)} ${u(y1)}`, `L ${u(x + r)} ${u(y2)}`];
  if (capB === 'round') {
    parts.push(`A ${u(r)} ${u(r)} 0 0 1 ${u(x - r)} ${u(y2)}`);
  } else {
    parts.push(`L ${u(x - r)} ${u(y2)}`);
  }
  parts.push(`L ${u(x - r)} ${u(y1)}`);
  if (capT === 'round') {
    parts.push(`A ${u(r)} ${u(r)} 0 0 1 ${u(x + r)} ${u(y1)}`);
  }
  parts.push('Z');
  return parts.join(' ');
}

// Split a 1D interval [start, end] around sorted cut centers, each carving [c - half, c + half].
function splitInterval(start, end, cuts) {
  const segs = [];
  let cur = start;
  let capStart = 'round';
  for (const c of cuts) {
    segs.push([cur, c - half, capStart, 'butt']);
    cur = c + half;
    capStart = 'butt';
  }
  segs.push([cur, end, capStart, 'round']);
  return segs;
}

function buildMarkElements(palette) {
  const lines = [];
  const start = markX - reach;
  const end = start + span;

  // Weft (horizontal) threads: cut where warp passes over weft ((i + j) % 2 === 1).
  for (let j = 0; j < 3; ++j) {
    const y = markY + j * pitch;
    const cuts = [];
    for (let i = 0; i < 3; ++i) {
      if ((i + j) % 2 === 1) cuts.push(markX + i * pitch);
    }
    for (const [x1, x2, capL, capR] of splitInterval(start, end, cuts)) {
      lines.push(`  <path d="${hBar(x1, x2, y, capL, capR)}" fill="${palette.weft[j]}"/>`);
    }
  }

  // Warp (vertical) threads: cut where weft passes over warp ((i + j) % 2 === 0).
  for (let i = 0; i < 3; ++i) {
    const x = markX + i * pitch;
    const cuts = [];
    for (let j = 0; j < 3; ++j) {
      if ((i + j) % 2 === 0) cuts.push(markY + j * pitch);
    }
    for (const [y1, y2, capT, capB] of splitInterval(start, end, cuts)) {
      lines.push(`  <path d="${vBar(x, y1, y2, capT, capB)}" fill="${palette.warp}"/>`);
    }
  }

  return lines;
}

function buildWordElements(palette) {
  const lines = [];

  // w: unbroken round-capped polyline stroke.
  const wp = [[0, -height], [12.5, 0], [25, -height * 0.74], [37.5, 0], [50, -height]];
  const wd = wp.map(([px, py], k) => `${k ? 'L' : 'M'} ${u(wX + px)} ${u(base + py)}`).join(' ');
  lines.push(`  <path d="${wd}" fill="none" stroke="${palette.ink}" stroke-width="${u(thread)}" stroke-linecap="round" stroke-linejoin="round"/>`);

  // e: unbroken round-capped path stroke.
  const er = height / 2 - r;
  const cx = eX + height / 2;
  const cy = base - height / 2;
  const turn = 70 * Math.PI / 180;
  const ed = `M ${u(cx - er)} ${u(cy)} L ${u(cx + er)} ${u(cy)} ` +
    `A ${u(er)} ${u(er)} 0 1 0 ${u(cx + er * Math.cos(turn))} ${u(cy + er * Math.sin(turn))}`;
  lines.push(`  <path d="${ed}" fill="none" stroke="${palette.ink}" stroke-width="${u(thread)}" stroke-linecap="round" stroke-linejoin="round"/>`);

  // f: vertical stem parted cleanly by the crossbar at [cross - half, cross + half].
  const fTop = base - 72;
  lines.push(`  <path d="${vBar(fx, cross + half, base, 'butt', 'round')}" fill="${palette.ink}"/>`);
  const fTopOutline = [
    `M ${u(fx - r)} ${u(cross - half)}`,
    `L ${u(fx - r)} ${u(fTop + hook)}`,
    `A ${u(hook + r)} ${u(hook + r)} 0 0 1 ${u(fx + hook)} ${u(fTop - r)}`,
    `L ${u(fx + hook + 8)} ${u(fTop - r)}`,
    `A ${u(r)} ${u(r)} 0 0 1 ${u(fx + hook + 8)} ${u(fTop + r)}`,
    `L ${u(fx + hook)} ${u(fTop + r)}`,
    `A ${u(hook - r)} ${u(hook - r)} 0 0 0 ${u(fx + r)} ${u(fTop + hook)}`,
    `L ${u(fx + r)} ${u(cross - half)}`,
    'Z',
  ].join(' ');
  lines.push(`  <path d="${fTopOutline}" fill="${palette.ink}"/>`);

  // Shared f/t crossbar: passes over f, parted cleanly by t at [tx - half, tx + half].
  lines.push(`  <path d="${hBar(fx - 14, tx - half, cross, 'round', 'butt')}" fill="${palette.bar}"/>`);
  lines.push(`  <path d="${hBar(tx + half, tx + 16, cross, 'butt', 'round')}" fill="${palette.bar}"/>`);

  // t: passes over the crossbar, unbroken round-capped stroke.
  const tTop = base - 62;
  const td = `M ${u(tx)} ${u(tTop)} L ${u(tx)} ${u(base - hook)} ` +
    `A ${u(hook)} ${u(hook)} 0 0 0 ${u(tx + hook)} ${u(base)} L ${u(tx + hook + 6)} ${u(base)}`;
  lines.push(`  <path d="${td}" fill="none" stroke="${palette.ink}" stroke-width="${u(thread)}" stroke-linecap="round" stroke-linejoin="round"/>`);

  return lines;
}

function buildSvg({title, viewWidth, viewHeight, elements}) {
  return [
    `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 ${viewWidth} ${viewHeight}" width="${viewWidth}" height="${viewHeight}" role="img" aria-label="${title}">`,
    `  <title>${title}</title>`,
    ...elements,
    '</svg>',
    '',
  ].join('\n');
}

const colorMark = {warp: '#4f5bd5', weft: ['#f5a524', '#f25f5c', '#25b5a6']};
const variants = [
  // Horizontal lockups (740x272 SVG, rendered at 2x = 1480x544 transparent PNG).
  {
    name: 'weft-logo-color-light',
    title: 'Weft Logo (Color, for Light Backgrounds)',
    kind: 'lockup',
    palette: {...colorMark, ink: '#1b1e2b', bar: '#f25f5c'},
    pngWidth: 1480,
    pngHeight: 544,
  },
  {
    name: 'weft-logo-color-dark',
    title: 'Weft Logo (Color, for Dark Backgrounds)',
    kind: 'lockup',
    palette: {...colorMark, ink: '#f4f1ea', bar: '#f25f5c'},
    pngWidth: 1480,
    pngHeight: 544,
  },
  {
    name: 'weft-logo-dark',
    title: 'Weft Logo (Light Threads, for Dark Backgrounds)',
    kind: 'lockup',
    palette: {warp: '#59607a', weft: ['#f4f1ea', '#f4f1ea', '#f4f1ea'], ink: '#f4f1ea', bar: '#f4f1ea'},
    pngWidth: 1480,
    pngHeight: 544,
  },
  {
    name: 'weft-logo-light',
    title: 'Weft Logo (Dark Threads, for Light Backgrounds)',
    kind: 'lockup',
    palette: {warp: '#b3b7c4', weft: ['#14161f', '#14161f', '#14161f'], ink: '#14161f', bar: '#14161f'},
    pngWidth: 1480,
    pngHeight: 544,
  },
  {
    name: 'weft-logo-mono-white',
    title: 'Weft Logo (Monochrome White)',
    kind: 'lockup',
    palette: {warp: '#ffffff', weft: ['#ffffff', '#ffffff', '#ffffff'], ink: '#ffffff', bar: '#ffffff'},
    pngWidth: 1480,
    pngHeight: 544,
  },
  {
    name: 'weft-logo-mono-black',
    title: 'Weft Logo (Monochrome Black)',
    kind: 'lockup',
    palette: {warp: '#000000', weft: ['#000000', '#000000', '#000000'], ink: '#000000', bar: '#000000'},
    pngWidth: 1480,
    pngHeight: 544,
  },
  // Standalone square woven marks (272x272 SVG, rendered at 512x512 transparent PNG).
  {
    name: 'weft-mark-color',
    title: 'Weft Mark (Color)',
    kind: 'mark',
    palette: colorMark,
    pngWidth: 512,
    pngHeight: 512,
  },
  {
    name: 'weft-mark-mono-white',
    title: 'Weft Mark (Monochrome White)',
    kind: 'mark',
    palette: {warp: '#ffffff', weft: ['#ffffff', '#ffffff', '#ffffff']},
    pngWidth: 512,
    pngHeight: 512,
  },
  {
    name: 'weft-mark-mono-black',
    title: 'Weft Mark (Monochrome Black)',
    kind: 'mark',
    palette: {warp: '#000000', weft: ['#000000', '#000000', '#000000']},
    pngWidth: 512,
    pngHeight: 512,
  },
];

const svgDir = resolve(outDir, 'svg');
const pngDir = resolve(outDir, 'png');
mkdirSync(svgDir, {recursive: true});
mkdirSync(pngDir, {recursive: true});

const renderedSvgs = [];
for (const v of variants) {
  const isLockup = v.kind === 'lockup';
  const viewWidth = isLockup ? lockupWidth * scale : markSize * scale;
  const viewHeight = isLockup ? lockupHeight * scale : markSize * scale;
  const elements = isLockup
    ? [...buildMarkElements(v.palette), ...buildWordElements(v.palette)]
    : buildMarkElements(v.palette);
  const svgText = buildSvg({title: v.title, viewWidth, viewHeight, elements});
  writeFileSync(resolve(svgDir, `${v.name}.svg`), svgText, 'utf8');
  renderedSvgs.push({...v, svgText});
}
console.log(`Wrote ${renderedSvgs.length} SVG files to ${svgDir}`);

if (!existsSync(executable)) {
  throw new Error(`Chromium executable not found: ${executable}`);
}

const profile = mkdtempSync(join(tmpdir(), 'weft-brand-'));
const child = spawn(
  executable,
  [
    '--headless=new',
    '--no-first-run',
    '--disable-background-networking',
    '--remote-debugging-port=0',
    '--force-device-scale-factor=1',
    '--hide-scrollbars',
    '--user-data-dir=' + profile,
    'about:blank',
  ],
  {windowsHide: true, stdio: ['ignore', 'ignore', 'pipe']},
);

const sockets = [];
const connect = async (url) => {
  const ws = new WebSocket(url);
  sockets.push(ws);
  await new Promise((res, rej) => {
    ws.addEventListener('open', res, {once: true});
    ws.addEventListener('error', rej, {once: true});
  });
  let next = 0;
  const requests = new Map();
  ws.addEventListener('message', (event) => {
    const msg = JSON.parse(event.data);
    if (msg.id && requests.has(msg.id)) {
      const q = requests.get(msg.id);
      requests.delete(msg.id);
      clearTimeout(q.timer);
      msg.error ? q.reject(new Error(JSON.stringify(msg.error))) : q.done(msg.result);
    }
  });
  return (method, params = {}) => new Promise((done, reject) => {
    const id = ++next;
    const timer = setTimeout(() => {
      requests.delete(id);
      reject(new Error(`CDP timeout: ${method}`));
    }, 20000);
    requests.set(id, {done, reject, timer});
    ws.send(JSON.stringify({id, method, params}));
  });
};

try {
  const endpoint = await new Promise((resolveEndpoint, reject) => {
    let text = '';
    const limit = setTimeout(() => reject(new Error('Chromium startup timeout')), 20000);
    child.on('error', reject);
    child.stderr.on('data', (chunk) => {
      text += chunk;
      const m = text.match(/DevTools listening on ws:\/\/127\.0\.0\.1:(\d+)\//);
      if (m) {
        clearTimeout(limit);
        resolveEndpoint('http://127.0.0.1:' + m[1]);
      }
    });
  });
  const tab = (await (await fetch(endpoint + '/json/list')).json()).find((t) => t.type === 'page');
  const call = await connect(tab.webSocketDebuggerUrl);
  await call('Page.enable');
  await call('Emulation.setDefaultBackgroundColorOverride', {color: {r: 0, g: 0, b: 0, a: 0}});

  for (const item of renderedSvgs) {
    await call('Emulation.setDeviceMetricsOverride', {
      width: item.pngWidth,
      height: item.pngHeight,
      deviceScaleFactor: 1,
      mobile: false,
    });
    const html = `<!doctype html><html><head><meta charset=utf-8><style>` +
      `html,body{margin:0;padding:0;width:${item.pngWidth}px;height:${item.pngHeight}px;overflow:hidden;background:transparent}` +
      `svg{display:block;width:100%;height:100%}</style></head><body>${item.svgText}</body></html>`;
    const {frameTree} = await call('Page.getFrameTree');
    await call('Page.setDocumentContent', {frameId: frameTree.frame.id, html});
    // Wait two animation frames to ensure rasterization completes.
    await call('Runtime.evaluate', {
      expression: 'new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)))',
      awaitPromise: true,
    });
    const shot = await call('Page.captureScreenshot', {
      format: 'png',
      captureBeyondViewport: false,
      fromSurface: true,
    });
    writeFileSync(resolve(pngDir, `${item.name}.png`), Buffer.from(shot.data, 'base64'));
  }
  console.log(`Wrote ${renderedSvgs.length} transparent PNG files to ${pngDir}`);
} finally {
  for (const ws of sockets) ws.close();
  if (child.exitCode === null) {
    const exited = new Promise((res) => child.once('exit', res));
    child.kill();
    await Promise.race([exited, new Promise((res) => setTimeout(res, 2000))]);
  }
  try {
    rmSync(profile, {recursive: true, force: true, maxRetries: 3, retryDelay: 100});
  } catch {
    // Best-effort cleanup of temp Chromium profile on Windows.
  }
}
