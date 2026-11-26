import fs from 'node:fs';
import path from 'node:path';

function parseArgs(argv) {
  const args = {};
  for (let i = 2; i < argv.length; ++i) {
    const k = argv[i];
    if (k.startsWith('--')) {
      const key = k.slice(2);
      const next = argv[i + 1];
      if (!next || next.startsWith('--')) args[key] = true;
      else { args[key] = next; ++i; }
    }
  }
  return args;
}

const args = parseArgs(process.argv);
const url = args.url;
const token = args.token;
const instanceDir = args['instance-dir'];
const outDir = args['out-dir'] || path.resolve('build/qa/m1-live');
const lowRd = Number(args['low-rd'] || 5);

if (!url || !token || !instanceDir) {
  console.error('Usage: node bedd_m1_verify.mjs --url ws://... --token ... --instance-dir <dir> [--out-dir <dir>] [--low-rd 5]');
  process.exit(2);
}

fs.mkdirSync(outDir, { recursive: true });
const modDir = path.join(instanceDir, 'mods', 'HorizonBedrock');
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
async function pressKey(key, holdMs = 80, afterMs = 250) {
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
  ws.onerror = (e) => reject(new Error(`WS error: ${e.message || e}`));
  setTimeout(() => reject(new Error('WS connect timeout')), 15000);
});

let exitCode = 0;
try {
  await call('ping');
  await call('focus').catch(() => {});

  let playAttempt = 0;
  for (let step = 0; step < 65; ++step) {
    const w = await call('world');
    if (w.ok && w.inLevel && w.player && !String(w.topScreen || '').includes('progress_screen')) {
      console.log(`[inLevel]`, JSON.stringify(w));
      break;
    }
    if (w.ok && w.inLevel) {
      console.log(`[loading step=${step}] topScreen=${w.topScreen}`);
      await sleep(1500);
      continue;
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
      await pressKey('ESC', 80, 1200);
      const u2 = await call('ui');
      if ((u2.screen || '').toLowerCase().includes('sign-in')) {
        await pressKey('LEFT', 80, 200);
        await pressKey('ENTER', 100, 1200);
      }
      continue;
    }
    if (screen === 'start_screen') {
      if (view.includes('游戏') || view.toLowerCase().includes('play')) {
        await pressKey('DOWN', 80, 150);
        await pressKey('UP', 80, 150);
        await pressKey('ENTER', 100, 2200);
        continue;
      }
      await sleep(1000);
      continue;
    }
    if (screen.includes('settings') || screen.includes('create-new-world') || screen.includes('edit-world') || screen.includes('disconnected')) {
      await pressKey('ESC', 80, 1500);
      if (screen.includes('disconnected')) await pressKey('ENTER', 100, 1500);
      continue;
    }
    if (screen.includes('/play')) {
      ++playAttempt;
      if (playAttempt === 1) {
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
      continue;
    }
    if (view.includes('继续') || view.includes('确定') || view.includes('proceed') || view.includes('continue')) {
      await pressKey('ENTER', 100, 1500);
      continue;
    }
    await sleep(1200);
  }

  const wIn = await call('world');
  if (!wIn.ok || !wIn.inLevel) {
    await saveScreenshot('failed_nav.png');
    throw new Error(`Did not enter level; state=${JSON.stringify(wIn)}`);
  }

  // Phase 1: Wait at RD=16 for singleplayer pre-import + live spiral scan + initial LOD DB build
  await call('settings', { renderDistance: 16 }).catch(() => {});
  const baseYaw = wIn.player?.rot?.yaw ?? 58.0;
  await call('look', { pitch: 6, yaw: baseYaw }).catch(() => {});
  await sleep(8000);
  await saveScreenshot('01_rd16_live.png');

  // Phase 2: Drop vanilla renderDistance to lowRd (default 5 chunks = 80 blocks)
  // Vanilla unloads distant terrain beyond ~80m; HorizonBedrock M1 keeps the whole landscape visible!
  const setRes = await call('settings', { renderDistance: lowRd }).catch((e) => ({ ok: false, error: String(e) }));
  console.log(`[settings:lowRd=${lowRd}]`, JSON.stringify(setRes));
  await sleep(6000);
  await call('look', { pitch: 6, yaw: baseYaw }).catch(() => {});
  await sleep(1500);
  await saveScreenshot(`02_rd${lowRd}_horizon_on.png`);

  // Phase 3: Rotate camera +90 deg and +180 deg to inspect full 360-degree LOD horizon
  await call('look', { pitch: 6, yaw: baseYaw + 90 }).catch(() => {});
  await sleep(1500);
  await saveScreenshot(`03_rd${lowRd}_yaw90.png`);

  await call('look', { pitch: 6, yaw: baseYaw - 90 }).catch(() => {});
  await sleep(1500);
  await saveScreenshot(`04_rd${lowRd}_yaw270.png`);

  // Trigger diagnostic capture to log bridge + engine state
  const modDataDir = path.join(modDir, 'data');
  const capturesDir = path.join(modDataDir, 'captures');
  fs.mkdirSync(modDataDir, { recursive: true });
  const before = new Set(fs.existsSync(capturesDir) ? fs.readdirSync(capturesDir) : []);
  fs.writeFileSync(path.join(modDataDir, 'trigger_capture'), 'bedd_m1');
  for (let i = 0; i < 20; ++i) {
    await sleep(500);
    if (fs.existsSync(capturesDir)) {
      const added = fs.readdirSync(capturesDir).filter((f) => !before.has(f) && f.endsWith('_cpu.json'));
      if (added.length > 0) {
        console.log(`[capture] completed: ${added[0]}`);
        break;
      }
    }
  }

  // Restore RD=16 for cleanliness and let statusThread flush M1 capture diagnostics
  await sleep(1500);
  await call('settings', { renderDistance: 16 }).catch(() => {});
  await sleep(1000);

  // Check SQLite world cache files
  const worldsDir = path.join(modDataDir, 'worlds');
  if (fs.existsSync(worldsDir)) {
    const dbs = fs.readdirSync(worldsDir).map((name) => ({
      name,
      bytes: fs.statSync(path.join(worldsDir, name)).size,
    }));
    console.log('[worlds_db]', JSON.stringify(dbs));
  } else {
    console.log('[worlds_db] directory missing!');
  }
} catch (err) {
  console.error('[error]', err);
  exitCode = 1;
} finally {
  try { ws.close(); } catch {}
  setTimeout(() => process.exit(exitCode), 250);
}
