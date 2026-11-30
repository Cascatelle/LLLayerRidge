import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

function sendOsVirtualKeyToMinecraft(vkHex) {
  const ps = `
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class KeyBridge {
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
}
"@
$mc = Get-Process -Name 'Minecraft.Windows' -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
if (-not $mc) { throw 'Minecraft.Windows main window not found' }
[KeyBridge]::ShowWindow($mc.MainWindowHandle, 9) | Out-Null
[KeyBridge]::SetForegroundWindow($mc.MainWindowHandle) | Out-Null
Start-Sleep -Milliseconds 180
[KeyBridge]::keybd_event(${vkHex}, 0, 0, [UIntPtr]::Zero)
Start-Sleep -Milliseconds 180
[KeyBridge]::keybd_event(${vkHex}, 0, 2, [UIntPtr]::Zero)
`;
  execFileSync('powershell.exe', ['-NoProfile', '-Command', ps], { stdio: 'pipe', timeout: 10000 });
}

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
const outDir = args['out-dir'] || path.resolve('build/qa/v1-realworld');
fs.mkdirSync(outDir, { recursive: true });
const displayCheck = fileURLToPath(new URL('./check_comparison_sdr.py', import.meta.url));
const initialDisplay = execFileSync('py', ['-3', displayCheck, '--disable-hdr'], { windowsHide: true });
fs.writeFileSync(path.join(outDir, 'display-sdr.json'), initialDisplay);

const modDir = path.join(instanceDir, 'mods', 'HorizonBedrock');
const cfgPath = path.join(modDir, 'config', 'config.json');
const ws = new WebSocket(`${url}?token=${encodeURIComponent(token)}`);
const pending = new Map();
let seq = 0;

ws.onmessage = (ev) => {
  if (typeof ev.data !== 'string') return;
  const msg = JSON.parse(ev.data);
  const resolve = pending.get(msg.id);
  if (resolve) { pending.delete(msg.id); resolve(msg); }
};
const call = (op, payload = {}, timeoutMs = 25000) => new Promise((resolve, reject) => {
  const id = ++seq;
  const timer = setTimeout(() => { pending.delete(id); reject(new Error(`Timeout ${op}`)); }, timeoutMs);
  pending.set(id, (msg) => { clearTimeout(timer); resolve(msg); });
  ws.send(JSON.stringify({ id, op, ...payload }));
});
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function pressKey(key, holdMs = 80, afterMs = 300) {
  await call('key', { key, holdMs });
  await sleep(afterMs);
}
async function saveScreenshot(filename) {
  execFileSync('py', ['-3', displayCheck], { windowsHide: true });
  const shot = await call('screenshot', { format: 'png', maxWidth: 1280 }, 30000);
  if (shot.ok && shot.data) {
    const outPath = path.join(outDir, filename);
    fs.writeFileSync(outPath, Buffer.from(shot.data, 'base64'));
    console.log(`[screenshot] saved ${outPath} (${shot.width}x${shot.height})`);
    return outPath;
  }
  return null;
}

await new Promise((resolve, reject) => {
  ws.onopen = resolve;
  ws.onerror = (e) => reject(new Error(`WS error: ${e.message || e}`));
  setTimeout(() => reject(new Error('WS timeout')), 15000);
});

let exitCode = 0;
try {
  await call('ping');
  await call('focus').catch(() => {});

  let playAttempt = 0;
  let startAttempt = 0;
  for (let step = 0; step < 85; ++step) {
    const w = await call('world');
    if (w.ok && w.inLevel && w.player && !String(w.topScreen || '').includes('progress_screen')) {
      console.log('[inLevel]', JSON.stringify(w));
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
      await sleep(1200); continue;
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
    if (view.includes('受平台限制') || view.includes('继续') || view.includes('确定') || view.includes('proceed') || view.includes('continue')) {
      await pressKey('ENTER', 100, 2200); continue;
    }
    if (screen === 'start_screen') {
      if (view.includes('游戏') || view.toLowerCase().includes('play')) {
        ++startAttempt;
        if (startAttempt === 1) {
          await pressKey('LEFT', 80, 150);
          await pressKey('LEFT', 80, 150);
          await pressKey('UP', 80, 150);
          await pressKey('UP', 80, 150);
          await pressKey('UP', 80, 150);
          await pressKey('ENTER', 100, 2200);
        } else if (startAttempt === 2) {
          await pressKey('DOWN', 80, 150);
          await pressKey('UP', 80, 150);
          await pressKey('ENTER', 100, 2200);
        } else {
          await pressKey('UP', 80, 150);
          await pressKey('ENTER', 100, 2200);
        }
        continue;
      }
      await sleep(1000); continue;
    }
    if (screen.includes('dressing') || screen.includes('persona') || screen.includes('non_scrollable_sdl_screen') ||
        screen.includes('store') || screen.includes('marketplace') || screen.includes('profile') ||
        screen.includes('settings') || screen.includes('create-new-world') || screen.includes('edit-world') ||
        screen.includes('disconnected')) {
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
    await pressKey('ESC', 80, 1200);
  }

  const wIn = await call('world');
  if (!wIn.ok || !wIn.inLevel) {
    await saveScreenshot('failed_nav.png');
    throw new Error(`Not in level: ${JSON.stringify(wIn)}`);
  }

  // Wait 14s at RD=16 so background LevelDB pre-importer finishes importing hundreds of distant tiles
  await call('settings', { renderDistance: 16 }).catch(() => {});
  const baseYaw = wIn.player?.rot?.yaw ?? 0;
  await call('look', { pitch: 5, yaw: baseYaw }).catch(() => {});
  await sleep(14000);
  await saveScreenshot('01_realworld_rd16_yaw0.png');

  await call('look', { pitch: 5, yaw: baseYaw + 90 }).catch(() => {});
  await sleep(1500);
  await saveScreenshot('02_realworld_rd16_yaw90.png');

  await call('look', { pitch: 5, yaw: baseYaw + 180 }).catch(() => {});
  await sleep(1500);
  await saveScreenshot('03_realworld_rd16_yaw180.png');

  await call('look', { pitch: 5, yaw: baseYaw - 90 }).catch(() => {});
  await sleep(1500);
  await saveScreenshot('04_realworld_rd16_yaw270.png');

  // Drop RD to 6 chunks so the entire 96m -> 1500m real survival megaworld is pure HorizonBedrock LOD!
  await call('settings', { renderDistance: 6 }).catch(() => {});
  await sleep(6000);
  await call('look', { pitch: 5, yaw: baseYaw }).catch(() => {});
  await sleep(1500);
  await saveScreenshot('05_realworld_rd6_lod_on.png');

  await call('look', { pitch: 5, yaw: baseYaw + 90 }).catch(() => {});
  await sleep(1500);
  await saveScreenshot('06_realworld_rd6_yaw90.png');

  const sendHotkey = async (vkHex, keyName) => {
    try {
      sendOsVirtualKeyToMinecraft(vkHex);
      console.log(`[hotkey] sent OS VK ${vkHex} (${keyName})`);
    } catch (e) {
      console.log(`[hotkey] OS VK fallback to BeDD key ${keyName}: ${String(e.message || e).split('\n')[0]}`);
      await call('focus').catch(() => {});
      await pressKey(keyName, 180, 200);
    }
  };

  // Test F10 config hot-reload (valid change 128 -> 96, invalid JSON rollback, restore 128) & F9 toggle via real OS VK input
  if (fs.existsSync(cfgPath)) {
    const orig = fs.readFileSync(cfgPath, 'utf8');
    const parsed = JSON.parse(orig);
    parsed.lodRadiusChunks = 96;
    fs.writeFileSync(cfgPath, JSON.stringify(parsed, null, 2) + '\n');
    console.log('[f10] sending VK_F10 for lodRadiusChunks=96');
    await sendHotkey('0x79', 'F10');
    await sleep(1800);

    // Invalid JSON rollback test
    fs.writeFileSync(cfgPath, '{ invalid json for rollback test');
    console.log('[f10] sending VK_F10 for invalid JSON rollback test');
    await sendHotkey('0x79', 'F10');
    await sleep(1400);

    // Restore original config
    fs.writeFileSync(cfgPath, orig);
    console.log('[f10] sending VK_F10 to restore original config');
    await sendHotkey('0x79', 'F10');
    await sleep(2200);

    // Test F9 toggle OFF -> screenshot -> F9 toggle ON -> screenshot
    console.log('[f9] sending VK_F9 (toggle OFF)');
    await sendHotkey('0x78', 'F9');
    await sleep(1200);
    await saveScreenshot('07_realworld_rd6_f9_off.png');

    console.log('[f9] sending VK_F9 (toggle ON)');
    await sendHotkey('0x78', 'F9');
    await sleep(1200);
    await saveScreenshot('08_realworld_rd6_f9_on.png');
  }

  // Trigger diagnostic capture
  const modDataDir = path.join(modDir, 'data');
  const capturesDir = path.join(modDataDir, 'captures');
  fs.mkdirSync(modDataDir, { recursive: true });
  const before = new Set(fs.existsSync(capturesDir) ? fs.readdirSync(capturesDir) : []);
  fs.writeFileSync(path.join(modDataDir, 'trigger_capture'), 'bedd_v1_realworld');
  for (let i = 0; i < 20; ++i) {
    await sleep(500);
    if (fs.existsSync(capturesDir)) {
      const added = fs.readdirSync(capturesDir).filter((f) => !before.has(f) && f.endsWith('_cpu.json'));
      if (added.length > 0) { console.log('[capture]', added[0]); break; }
    }
  }
  await sleep(2000);
  await call('settings', { renderDistance: 16 }).catch(() => {});
  await sleep(1000);
} catch (err) {
  console.error('[error]', err);
  exitCode = 1;
} finally {
  try { ws.close(); } catch {}
  setTimeout(() => process.exit(exitCode), 250);
}
