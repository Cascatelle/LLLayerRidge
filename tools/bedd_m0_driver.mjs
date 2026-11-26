import fs from 'node:fs';
import path from 'node:path';

function parseArgs(argv) {
  const args = {};
  for (let i = 2; i < argv.length; ++i) {
    const k = argv[i];
    if (k.startsWith('--')) {
      const key = k.slice(2);
      const next = argv[i + 1];
      if (!next || next.startsWith('--')) {
        args[key] = true;
      } else {
        args[key] = next;
        ++i;
      }
    }
  }
  return args;
}

const args = parseArgs(process.argv);
const url = args.url;
const token = args.token;
const instanceDir = args['instance-dir'];
const outDir = args['out-dir'] || path.resolve('build/qa/m0-live');
const enableGpuProbe = args['enable-gpu-probe'] === true;
const expectGpu = args['expect-gpu'] === true;
const pocMode = typeof args['poc-mode'] === 'string' ? args['poc-mode'] : null;
const pocDb = typeof args['poc-db'] === 'string' ? args['poc-db'] : null;
const configureOnly = (enableGpuProbe || pocMode !== null || pocDb !== null) && !url && !token && !expectGpu;

if (!instanceDir || ((!url || !token) && !configureOnly)) {
  console.error('Capture: node bedd_m0_driver.mjs --url ws://... --token ... --instance-dir <dir> [--out-dir <dir>] [--expect-gpu]');
  console.error('Before launch: node bedd_m0_driver.mjs --instance-dir <dir> [--enable-gpu-probe] [--poc-mode off|occlusion_ring|sqlite_preview] [--poc-db <path>]');
  process.exit(2);
}

const modDir = path.join(instanceDir, 'mods', 'HorizonBedrock');
if (enableGpuProbe || pocMode !== null || pocDb !== null) {
  const configPath = path.join(modDir, 'config', 'config.json');
  const config = fs.existsSync(configPath) ? JSON.parse(fs.readFileSync(configPath, 'utf8').replace(/^\uFEFF/, '')) : {};
  if (!config || typeof config !== 'object' || Array.isArray(config)) {
    throw new Error(`Expected a JSON object in ${configPath}`);
  }
  let dirty = false;
  if (enableGpuProbe && config.enableD3d12TopologyProbe !== true) {
    config.enableD3d12TopologyProbe = true;
    dirty = true;
  }
  if (pocMode !== null && config.pocMode !== pocMode) {
    config.pocMode = pocMode;
    config.enableLodBridge = pocMode !== 'off';
    dirty = true;
  }
  if (pocDb !== null && config.pocWorldDbPath !== pocDb) {
    config.pocWorldDbPath = pocDb;
    dirty = true;
  }
  if (dirty || !fs.existsSync(configPath)) {
    fs.mkdirSync(path.dirname(configPath), { recursive: true });
    const temporary = `${configPath}.bedd-${process.pid}.tmp`;
    try {
      fs.writeFileSync(temporary, JSON.stringify(config, null, 2) + '\n', { flag: 'wx' });
      fs.renameSync(temporary, configPath);
    } finally {
      fs.rmSync(temporary, { force: true });
    }
  }
  console.log(`[config] updated ${configPath} (gpuProbe=${config.enableD3d12TopologyProbe}, pocMode=${config.pocMode})`);
  if (!url) process.exit(0);
}

fs.mkdirSync(outDir, { recursive: true });

const ws = new WebSocket(`${url}?token=${encodeURIComponent(token)}`);
const pending = new Map();
let seq = 0;

ws.onmessage = (ev) => {
  if (typeof ev.data !== 'string') return;
  const msg = JSON.parse(ev.data);
  const resolve = pending.get(msg.id);
  if (resolve) {
    pending.delete(msg.id);
    resolve(msg);
  }
};

const call = (op, payload = {}, timeoutMs = 20000) => new Promise((resolve, reject) => {
  const id = ++seq;
  const timer = setTimeout(() => {
    pending.delete(id);
    reject(new Error(`Timeout waiting for ${op} (id=${id})`));
  }, timeoutMs);
  pending.set(id, (msg) => {
    clearTimeout(timer);
    resolve(msg);
  });
  ws.send(JSON.stringify({ id, op, ...payload }));
});

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function pressKey(key, holdMs = 80, afterMs = 200) {
  await call('key', { key, holdMs });
  await sleep(afterMs);
}

async function saveScreenshot(filename) {
  const shot = await call('screenshot', { format: 'png', maxWidth: 1280 }, 30000);
  if (shot.ok && shot.data) {
    const outPath = path.join(outDir, filename);
    fs.writeFileSync(outPath, Buffer.from(shot.data, 'base64'));
    console.log(`[screenshot] saved ${outPath} (${shot.width}x${shot.height})`);
    return outPath;
  }
  console.log(`[screenshot] failed:`, JSON.stringify(shot));
  return null;
}

await new Promise((resolve, reject) => {
  ws.onopen = resolve;
  ws.onerror = (e) => reject(new Error(`WebSocket error: ${e.message || e}`));
});

try {
  const ping = await call('ping');
  console.log('[ping]', JSON.stringify(ping));
  await call('focus').catch(() => {});

  let playAttempt = 0;
  for (let step = 0; step < 65; ++step) {
    const w = await call('world');
    if (w.ok && w.inLevel && w.player) {
      console.log('[inLevel]', JSON.stringify(w));
      break;
    }
    const uiText = await call('ui');
    const screen = (uiText.screen || w.topScreen || '').toLowerCase();
    const view = uiText.view || '';
    console.log(`[nav step=${step}] topScreen=${w.topScreen} uiScreen=${uiText.screen}`);

    if (!screen || screen.includes('toast') || screen.includes('progress') || screen.includes('loading') || screen.includes('generating')) {
      await sleep(1200);
      continue;
    }

    if (screen.includes('sign-in') || screen.includes('signin') || view.includes('过一会吧') || view.includes('以后再说')) {
      console.log('[sign-in modal] pressing ESC to dismiss sign-in');
      await pressKey('ESC', 80, 1200);
      // Fallback if ESC didn't dismiss
      const u2 = await call('ui');
      if ((u2.screen || '').toLowerCase().includes('sign-in')) {
        await pressKey('LEFT', 80, 200);
        await pressKey('ENTER', 100, 1200);
      }
      continue;
    }

    if (screen === 'start_screen') {
      if (view.includes('游戏') || view.toLowerCase().includes('play')) {
        console.log('[start_screen] DOWN -> UP -> ENTER to open Play');
        await pressKey('DOWN', 80, 150);
        await pressKey('UP', 80, 150);
        await pressKey('ENTER', 100, 2200);
        continue;
      }
      await sleep(1000);
      continue;
    }

    if (screen.includes('settings') || screen.includes('create-new-world') || screen.includes('edit-world') || screen.includes('disconnected')) {
      console.log(`[subscreen ${screen}] pressing ESC/ENTER to return`);
      await pressKey('ESC', 80, 1500);
      if (screen.includes('disconnected')) {
        await pressKey('ENTER', 100, 1500);
      }
      continue;
    }

    if (screen.includes('/play')) {
      ++playAttempt;
      console.log(`[play attempt=${playAttempt}] navigating to world card 0 via arrow keys`);
      if (playAttempt === 1) {
        // Fresh /play/all: focus on 世界(1) tab -> DOWN to layout button/create -> DOWN to world card 0 -> ENTER
        await pressKey('DOWN', 80, 250);
        await pressKey('DOWN', 80, 250);
        await pressKey('ENTER', 100, 2500);
      } else if (playAttempt === 2) {
        await pressKey('DOWN', 80, 250);
        await pressKey('LEFT', 80, 250);
        await pressKey('ENTER', 100, 2500);
      } else if (playAttempt === 3) {
        await pressKey('DOWN', 80, 250);
        await pressKey('DOWN', 80, 250);
        await pressKey('DOWN', 80, 250);
        await pressKey('LEFT', 80, 250);
        await pressKey('ENTER', 100, 2500);
      } else {
        await pressKey('LEFT', 80, 250);
        await pressKey('DOWN', 80, 250);
        await pressKey('ENTER', 100, 2500);
      }
      await saveScreenshot(`play_after_attempt_${playAttempt}.png`);
      continue;
    }

    // Any confirmation dialog while loading world
    if (view.includes('继续') || view.includes('确定') || view.includes('proceed') || view.includes('continue')) {
      console.log('[modal] pressing ENTER on confirmation');
      await pressKey('ENTER', 100, 1500);
      continue;
    }

    console.log('[nav] waiting on screen:\n' + view.slice(0, 600));
    await sleep(1200);
  }

  const wIn = await call('world');
  if (!wIn.ok || !wIn.inLevel) {
    await saveScreenshot('failed_nav.png');
    throw new Error(`Did not enter level; state=${JSON.stringify(wIn)}`);
  }

  // Stabilize in world, look toward horizon, walk briefly + nudge render distance to trigger SubChunk updates
  await sleep(4000);
  const rd0 = await call('settings');
  console.log('[settings:before]', JSON.stringify(rd0));
  await call('look', { pitch: 5, yaw: wIn.player?.rot?.yaw ?? 0 }).catch(() => {});
  await call('input', { forward: true, durationMs: 600 }).catch(() => {});
  await sleep(1200);
  await call('settings', { renderDistance: 12 }).catch(() => {});
  await sleep(1000);
  await call('settings', { renderDistance: 16 }).catch(() => {});
  await sleep(2500);

  // Trigger HorizonBedrock M0 capture via trigger_capture file
  const modDataDir = path.join(modDir, 'data');
  const capturesDir = path.join(modDataDir, 'captures');
  fs.mkdirSync(modDataDir, { recursive: true });
  const before = new Set(fs.existsSync(capturesDir) ? fs.readdirSync(capturesDir) : []);

  const triggerPath = path.join(modDataDir, 'trigger_capture');
  fs.writeFileSync(triggerPath, 'bedd_m0');
  console.log(`[capture] wrote trigger file: ${triggerPath}`);

  let cpuFile;
  let gpuFile;
  for (let i = 0; i < 40; ++i) {
    await sleep(500);
    if (fs.existsSync(capturesDir)) {
      const files = new Set(fs.readdirSync(capturesDir).filter((file) => !before.has(file)));
      const newCpuFiles = [...files].filter((file) => file.endsWith('_cpu.json')).sort().reverse();
      const pairedCpu = newCpuFiles.find((file) => files.has(file.replace(/_cpu\.json$/, '_gpu.json')));
      cpuFile = pairedCpu ?? newCpuFiles[0];
      if (cpuFile) {
        const pairedName = cpuFile.replace(/_cpu\.json$/, '_gpu.json');
        if (pairedCpu) gpuFile = pairedName;
        if (!expectGpu || gpuFile) break;
      }
    }
  }

  await saveScreenshot('ingame.png');
  for (const file of [cpuFile, gpuFile].filter(Boolean)) {
    const capturedFile = path.join(capturesDir, file);
    const destCopy = path.join(outDir, file);
    fs.copyFileSync(capturedFile, destCopy);
    console.log(`[capture] copied ${capturedFile} -> ${destCopy}`);
  }
  if (!cpuFile || (expectGpu && !gpuFile)) {
    console.error(cpuFile ? `[capture] no GPU JSON paired with ${cpuFile} within 20s`
      : '[capture] no new *_cpu.json appeared within 20s');
    process.exitCode = 1;
  }
} finally {
  ws.close();
}
