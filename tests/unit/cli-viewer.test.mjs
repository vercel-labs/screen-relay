import assert from 'node:assert/strict';
import { after, test } from 'node:test';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { buildSync } from 'esbuild';

const root = fileURLToPath(new URL('../..', import.meta.url));
const directory = mkdtempSync(join(root, '.cli-viewer-test-'));
after(() => rmSync(directory, { recursive: true, force: true }));
const nodeBanner = { js: "import { createRequire } from 'node:module'; const require = createRequire(import.meta.url);" };
const bundle = buildSync({ entryPoints: [join(root, 'src/cli/host/viewer.ts')], bundle: true, external: ['yaml'], platform: 'node', format: 'esm', banner: nodeBanner, write: false });
const bundlePath = join(directory, 'viewer.mjs');
writeFileSync(bundlePath, bundle.outputFiles[0].contents);
const viewer = await import(pathToFileURL(bundlePath).href);
const page = '<head><title>screen-relay</title>\n<link rel="icon" href="data:,"></head>';

test('brands the viewer page title and icon, escaping the title', () => {
  const branded = viewer.brandViewerHtml(page, 'framework <dev>', 'data:image/svg+xml;base64,AAA');
  assert.match(branded, /<title>framework &lt;dev&gt;<\/title>/);
  assert.match(branded, /<link rel="icon" href="data:image\/svg\+xml;base64,AAA">/);
  assert.equal(viewer.brandViewerHtml(page, null, null), page);
});

test('writes a session copy of the viewer with the icon as a data URL', () => {
  const source = join(directory, 'source');
  const session = join(directory, 'session');
  mkdirSync(source, { recursive: true });
  mkdirSync(session, { recursive: true });
  writeFileSync(join(source, 'index.html'), page);
  writeFileSync(join(source, 'viewer.js'), '// viewer');
  const icon = join(directory, 'icon.svg');
  writeFileSync(icon, '<svg xmlns="http://www.w3.org/2000/svg"/>');
  const target = viewer.brandedViewer(source, session, 'spare', icon);
  const html = readFileSync(join(target, 'index.html'), 'utf8');
  assert.match(html, /<title>spare<\/title>/);
  assert.match(html, /href="data:image\/svg\+xml;base64,/);
  assert.equal(readFileSync(join(target, 'viewer.js'), 'utf8'), '// viewer');
});

test('refuses an icon that is too large or of another type', () => {
  const big = join(directory, 'big.png');
  writeFileSync(big, Buffer.alloc(viewer.MAX_VIEWER_ICON_BYTES + 1));
  assert.throws(() => viewer.iconDataUrl(big), /at most/);
  assert.throws(() => viewer.iconDataUrl(join(directory, 'icon.gif')), /\.svg, \.png/);
  assert.throws(() => viewer.iconDataUrl(join(directory, 'missing.svg')), /not found/);
});

