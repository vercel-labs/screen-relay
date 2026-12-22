import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { readdirSync } from 'node:fs';
import { dirname, join, relative } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '../..');

function modules(...dirs) {
  const found = [];
  for (const dir of dirs) {
    for (const name of readdirSync(join(root, dir), { recursive: true })) {
      if (name.endsWith('.mjs')) found.push(join(root, dir, name));
    }
  }
  return found.sort();
}

test('every test and script module parses', () => {
  const files = [...modules('tests', 'scripts'), join(root, 'build.mjs')];
  assert.ok(files.length > 0, 'found no modules to check');

  const broken = [];
  for (const file of files) {
    try {
      execFileSync(process.execPath, ['--check', file], { stdio: 'pipe' });
    } catch (error) {
      broken.push(`${relative(root, file)}\n${String(error.stderr ?? error.message).trim()}`);
    }
  }
  assert.deepEqual(broken, [], `these modules do not parse:\n\n${broken.join('\n\n')}`);
});
