import { build } from 'esbuild';
import { chmod, copyFile, mkdir, readFile } from 'node:fs/promises';
import { execFileSync } from 'node:child_process';

const { version } = JSON.parse(await readFile(new URL('./package.json', import.meta.url), 'utf8'));

const browserBuildOptions = {
  bundle: true,
  format: 'iife',
  platform: 'browser',
  target: 'es2020',
};

const entries = [
  { entry: 'src/cli/main.ts', outfile: 'dist/cli/relay.mjs' },
  { entry: 'src/sdk/index.ts', outfile: 'dist/sdk/index.js' },
  { entry: 'src/protocol/index.ts', outfile: 'dist/protocol/index.js', neutral: true },
];

await Promise.all(entries.map(async ({ entry, outfile, neutral }) => {
  await build({
    entryPoints: [entry],
    outfile,
    bundle: true,
    platform: neutral ? 'neutral' : 'node',
    format: 'esm',
    target: 'node20',
    define: { __RELAY_VERSION__: JSON.stringify(version) },
    banner: neutral ? {} : { js: "import { createRequire } from 'node:module'; const require = createRequire(import.meta.url);" },
    packages: 'bundle',
  });
  await chmod(outfile, 0o755);
}));
const worklet = await build({
  entryPoints: ['viewer/audio-worklet.ts'],
  write: false,
  ...browserBuildOptions,
});
const workletText = worklet.outputFiles[0].text;
await build({
  entryPoints: ['viewer/main.ts'],
  outfile: 'dist/viewer/viewer.js',
  ...browserBuildOptions,
  globalName: 'relayViewer',
  define: { __RELAY_AUDIO_WORKLET__: JSON.stringify(workletText) },
});
await mkdir('dist/viewer', { recursive: true });
await copyFile('viewer/index.html', 'dist/viewer/index.html');
execFileSync(process.execPath, ['node_modules/typescript/bin/tsc', '-p', 'tsconfig.build.json'], { stdio: 'inherit' });
