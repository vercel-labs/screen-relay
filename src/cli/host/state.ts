import { randomBytes } from 'node:crypto';
import { closeSync, fchmodSync, fstatSync, linkSync, lstatSync, openSync, readFileSync, readdirSync, readSync, renameSync, rmSync, writeFileSync } from 'node:fs';
import { execFileSync, spawn } from 'node:child_process';
import { homedir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { Failure } from '../output.js';
import { killTree, restrictWindowsPrivateFile, windowsStartTime } from './windows.js';

export type ProcessIdentity = { pid: number; start: string | null };
export type SessionData = Record<string, any>;

export function stateDir(name: string): string {
  if (!/^[A-Za-z0-9_-][A-Za-z0-9_.-]{0,63}$/.test(name)) {
    throw new Failure('invalid_input', `Invalid session name "${name}"`, 'Use letters, digits, ".", "_" or "-".');
  }
  return join(process.env.XDG_STATE_HOME || join(homedir(), '.local', 'state'), 'screen-relay', name);
}

export function readSession(name: string): SessionData | null {
  try {
    return JSON.parse(readFileSync(join(stateDir(name), 'session.json'), 'utf8')) as SessionData;
  } catch {
    return null;
  }
}

export function writeSession(directory: string, data: SessionData): void {
  const temporary = join(directory, 'session.json.tmp');
  writeFileSync(temporary, `${JSON.stringify(data, null, 2)}\n`);
  renameSync(temporary, join(directory, 'session.json'));
}

/** Writes a file only this user can read, removing any file or symlink already at that path instead of following it. */
export function writePrivateFile(path: string, contents: string): void {
  rmSync(path, { force: true });
  const descriptor = openSync(path, 'wx', 0o600);
  try {
    if (process.platform === 'win32') {
      restrictWindowsPrivateFile(path);
    } else {
      fchmodSync(descriptor, 0o600);
    }
    writeFileSync(descriptor, contents);
  } catch (error) {
    closeSync(descriptor);
    rmSync(path, { force: true });
    throw error;
  }
  closeSync(descriptor);
}

/** Atomically replaces a private file with owner-only permissions. */
export function swapPrivateFile(path: string, contents: string): void {
  const temporary = `${path}.${process.pid}.${randomBytes(4).toString('hex')}.tmp`;
  writePrivateFile(temporary, contents);
  try {
    renameSync(temporary, path);
  } catch (error) {
    rmSync(temporary, { force: true });
    throw error;
  }
}

function removeOwnedDir(dir: string, pattern: RegExp, identity: { dev: string; ino: string; uid: string } | undefined): void {
  if (!pattern.test(dir) || !identity || typeof process.getuid !== 'function') return;
  try {
    const stat = lstatSync(dir, { bigint: true });
    if (stat.isDirectory() && String(stat.dev) === identity.dev && String(stat.ino) === identity.ino &&
        String(stat.uid) === identity.uid && stat.uid === BigInt(process.getuid())) {
      rmSync(dir, { recursive: true, force: true });
    }
  } catch {}
}

export function cleanupWaylandRuntime(session: SessionData | null): boolean {
  if (session?.backend !== 'wayland' || typeof session.runtimeDir !== 'string') return false;
  const runtimeDir = session.runtimeDir;
  removeOwnedDir(runtimeDir, /^\/tmp\/relay-[a-zA-Z0-9]{6}$/, session.runtimeIdentity);
  if (session.environment?.XDG_RUNTIME_DIR === runtimeDir) delete session.environment.XDG_RUNTIME_DIR;
  if (typeof session.environment?.SWAYSOCK === 'string' && session.environment.SWAYSOCK.startsWith(`${runtimeDir}/`)) delete session.environment.SWAYSOCK;
  delete session.runtimeDir;
  delete session.runtimeIdentity;
  delete session.waylandDisplay;
  return true;
}

/** Removes the private audio directory a session created once its identity matches what is saved. */
export function cleanupAudioDir(session: SessionData | null): boolean {
  if (!session || typeof session.audioDir !== 'string') return false;
  const audioDir = session.audioDir;
  removeOwnedDir(audioDir, /^\/tmp\/sr-pa-[a-zA-Z0-9]{6}$/, session.audioIdentity);
  delete session.audioDir;
  delete session.audioIdentity;
  return true;
}

export function tail(path: string, lines = 20): string {
  try {
    const descriptor = openSync(path, 'r');
    try {
      const size = fstatSync(descriptor).size;
      const buffer = Buffer.alloc(Math.min(size, 65536));
      readSync(descriptor, buffer, 0, buffer.length, Math.max(0, size - buffer.length));
      return buffer.toString().split(/\r?\n/).slice(-lines).join('\n');
    } finally {
      closeSync(descriptor);
    }
  } catch {
    return '';
  }
}

/**
 * Finds the engine's ready line from the start of its log, where the engine writes it before warnings can push it away.
 * Reads forward in chunks and stops at the first match or after `limit` bytes.
 */
export function readyMessage(path: string, pid: number, limit = 4 * 1024 * 1024): Record<string, any> | null {
  const match = (line: string): Record<string, any> | null => {
    if (!line.startsWith('{')) return null;
    try {
      const message = JSON.parse(line);
      return message.ready === true && message.pid === pid ? message : null;
    } catch {
      return null;
    }
  };
  let descriptor: number;
  try {
    descriptor = openSync(path, 'r');
  } catch {
    return null;
  }
  try {
    const buffer = Buffer.alloc(Math.min(64 * 1024, limit));
    let rest = '';
    for (let position = 0; position < limit;) {
      const read = readSync(descriptor, buffer, 0, Math.min(buffer.length, limit - position), position);
      if (read === 0) break;
      position += read;
      const lines = `${rest}${buffer.subarray(0, read).toString()}`.split(/\r?\n/);
      rest = lines.pop() ?? '';
      for (const line of lines) {
        const message = match(line);
        if (message) return message;
      }
    }
    return match(rest);
  } catch {
    return null;
  } finally {
    closeSync(descriptor);
  }
}

/** Reads a process start time from ps, the only source macOS has without /proc. */
function darwinStartTime(pid: number): string | null {
  try {
    const output = execFileSync('ps', ['-o', 'lstart=', '-p', String(pid)], {
      encoding: 'utf8',
      timeout: 2000,
      env: { ...process.env, LC_ALL: 'C' },
    }).trim();
    const started = Date.parse(output);
    return Number.isNaN(started) ? output : String(started);
  } catch {
    return null;
  }
}

export function startTime(pid: number): string | null {
  if (process.platform === 'win32') return windowsStartTime(pid);
  if (process.platform === 'darwin') return darwinStartTime(pid);
  try {
    const stat = readFileSync(`/proc/${pid}/stat`, 'utf8');
    const fields = stat.slice(stat.lastIndexOf(')') + 2).split(/\s+/);
    return fields[0] === 'Z' ? null : fields[19] ?? null;
  } catch {
    return null;
  }
}

export function alive(record: unknown): boolean {
  if (!record || typeof record !== 'object') return false;
  const value = record as Partial<ProcessIdentity>;
  if (process.platform === 'win32' && value.start === null) return false;
  return typeof value.pid === 'number' && value.start !== undefined && startTime(value.pid) === value.start;
}

export function identity(pid: number): ProcessIdentity {
  return { pid, start: startTime(pid) };
}

/** Creates a lock file that names this process as its owner, whole or not at all. Returns false when the file already exists. */
export function claimLock(file: string): boolean {
  const claim = `${file}.${process.pid}`;
  writeFileSync(claim, JSON.stringify(identity(process.pid)));
  try {
    linkSync(claim, file);
    return true;
  } catch (error) {
    if ((error as NodeJS.ErrnoException).code !== 'EEXIST') throw error;
    return false;
  } finally {
    rmSync(claim, { force: true });
  }
}

/** Whether the process that claimed a lock file is still running. A missing, empty, or unreadable file has no owner. */
export function lockOwnerAlive(file: string): boolean {
  try {
    return alive(JSON.parse(readFileSync(file, 'utf8')));
  } catch {
    return false;
  }
}

/** Signals every Linux process carrying this session's SCREEN_RELAY_SESSION marker; on macOS the app watcher stops each app it holds. */
export async function sweep(directory: string, signal?: AbortSignal): Promise<void> {
  if (process.platform === 'darwin' || process.platform === 'win32') return;
  const marker = Buffer.from(`SCREEN_RELAY_SESSION=${directory}`);
  for (const killSignal of ['SIGTERM', 'SIGKILL'] as const) {
    signal?.throwIfAborted();
    const found: number[] = [];
    let entries: string[];
    try {
      entries = readdirSync('/proc');
    } catch {
      return;
    }
    for (const entry of entries) {
      const pid = Number(entry);
      if (!Number.isInteger(pid) || pid === process.pid) continue;
      try {
        const environment = readFileSync(`/proc/${entry}/environ`);
        if (environment.toString().split('\0').some((entry) => entry === marker.toString())) {
          process.kill(pid, killSignal);
          found.push(pid);
        }
      } catch {}
    }
    if (!found.length) return;
    await delay(500, undefined, { signal });
  }
}

export async function reap(directory: string, session: SessionData | null, signal?: AbortSignal): Promise<void> {
  signal?.throwIfAborted();
  for (const record of Object.values(session?.components ?? {}) as unknown[]) {
    if (alive(record)) {
      try {
        if (process.platform === 'win32') killTree((record as ProcessIdentity).pid);
        else process.kill(-Number((record as ProcessIdentity).pid), 'SIGKILL');
      } catch {}
    }
  }
  await sweep(directory, signal);
}

/** Holds an exclusive lock file until close: flock on Linux, lockf on macOS, and a lock file on Windows. */
export async function lock(name: string, directory: string, fileName = 'lock'): Promise<{ close(): Promise<void> }> {
  const file = join(directory, fileName);
  const busy = () => fileName === 'lock'
    ? new Failure('already_running', `Session "${name}" is already running`,
      'Stop it with `screen-relay down --name ' + name + '` or pick another --name.')
    : new Failure('busy', `Another operation is already running on session "${name}"`, 'Wait for it to finish, then retry.');
  if (process.platform === 'win32') {
    while (!claimLock(file)) {
      if (lockOwnerAlive(file)) throw busy();
      rmSync(file, { force: true });
    }
    return { close: () => { rmSync(file, { force: true }); return Promise.resolve(); } };
  }
  const [command, args] = process.platform === 'darwin'
    ? ['lockf', ['-k', '-s', '-t', '0', file, 'sh', '-c', 'printf .; cat']]
    : ['flock', ['--exclusive', '--nonblock', '--conflict-exit-code', '75', file, 'sh', '-c', 'printf .; cat']];
  const child = spawn(command, args, { detached: true, stdio: ['pipe', 'pipe', 'ignore'] });
  const acquired = new Promise<void>((resolve, reject) => {
    let ready = false;
    child.stdout.on('data', () => {
      if (!ready) { ready = true; resolve(); }
    });
    child.once('error', reject);
    child.once('exit', (code) => reject(code === 75 ? busy() : new Failure('internal', `Cannot lock ${file}`, 'Check the state directory permissions with `screen-relay doctor`.')));
  });
  try {
    await acquired;
  } catch (error) {
    child.stdin.destroy();
    if (error instanceof Failure) throw error;
    throw new Failure('internal', `Cannot lock ${file}: ${String(error)}`, 'Check the state directory permissions with `screen-relay doctor`.');
  }
  return {
    close() {
      child.stdin.end();
      if (child.exitCode !== null || child.signalCode !== null) return Promise.resolve();
      return new Promise((resolve) => child.once('exit', () => resolve()));
    },
  };
}
