// LaunchServices brings the dedicated profile into the logged-in Mac user's foreground.
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { readFile } from 'node:fs/promises';
import path from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';

export async function launchChromeWindow(executable, profile, flags, startURL) {
  const app = executable.split('.app/')[0] + '.app';
  const launcher = spawn('/usr/bin/open', [
    '-W', '-n', '-a', app, '--args', ...flags, '--remote-debugging-port=0',
    '--app=' + startURL,
  ], { stdio: 'ignore' });
  const exited = once(launcher, 'exit');
  const portFile = path.join(profile, 'DevToolsActivePort');
  let endpoint;
  for (let attempt = 0; attempt < 100; attempt++) {
    if (launcher.exitCode !== null) throw Error('Chrome application exited during launch');
    try {
      const [port, browser] = (await readFile(portFile, 'utf8')).trim().split('\n');
      if (port && browser) {
        endpoint = 'ws://127.0.0.1:' + Number(port) + browser;
        break;
      }
    } catch (error) {
      if (error.code !== 'ENOENT') throw error;
    }
    await delay(80);
  }
  if (!endpoint) throw Error('Timed out waiting for Chrome DevTools to start');
  const socket = new WebSocket(endpoint);
  await once(socket, 'open');
  const message = once(socket, 'message');
  socket.send(JSON.stringify({ id: 0, method: 'SystemInfo.getProcessInfo' }));
  const [{ data }] = await message;
  const browser = JSON.parse(data).result.processInfo.find(p => p.type === 'browser');
  return { socket, exited, pid: browser.id };
}
