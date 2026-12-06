import { copyFileSync, mkdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import { extname, join } from 'node:path';
import { Failure } from '../output.js';

/** Largest icon file the viewer page embeds. */
export const MAX_VIEWER_ICON_BYTES = 64 * 1024;
const ICON_TYPES: Record<string, string> = { '.svg': 'image/svg+xml', '.png': 'image/png', '.ico': 'image/x-icon', '.webp': 'image/webp' };

function escapeHtml(text: string): string {
  return text.replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]!);
}

/** Reads an icon file as a data URL for the viewer page's favicon. */
export function iconDataUrl(file: string): string {
  const type = ICON_TYPES[extname(file).toLowerCase()];
  if (!type) throw new Failure('invalid_input', `viewer.icon must be an .svg, .png, .ico or .webp file: ${file}`);
  let size: number;
  try { size = statSync(file).size; }
  catch { throw new Failure('invalid_input', `viewer.icon not found: ${file}`, 'Set viewer.icon to a readable file.'); }
  if (size > MAX_VIEWER_ICON_BYTES) throw new Failure('invalid_input', `viewer.icon is ${size} bytes; at most ${MAX_VIEWER_ICON_BYTES} are allowed`);
  return `data:${type};base64,${readFileSync(file).toString('base64')}`;
}

/** Returns the viewer page with its title and favicon replaced; either may be left as it is. */
export function brandViewerHtml(html: string, title: string | null | undefined, icon: string | null | undefined): string {
  let page = html;
  if (title) page = page.replace(/<title>[^<]*<\/title>/, `<title>${escapeHtml(title)}</title>`);
  if (icon) page = page.replace(/<link rel="icon"[^>]*>/, `<link rel="icon" href="${escapeHtml(icon)}">`);
  return page;
}

/** Writes a session copy of the viewer with the configured title and icon, and returns its directory. */
export function brandedViewer(source: string, sessionDir: string, title: string | null | undefined, iconFile: string | null | undefined): string {
  const target = join(sessionDir, 'viewer');
  mkdirSync(target, { recursive: true, mode: 0o700 });
  const icon = iconFile ? iconDataUrl(iconFile) : null;
  writeFileSync(join(target, 'index.html'), brandViewerHtml(readFileSync(join(source, 'index.html'), 'utf8'), title, icon), { mode: 0o600 });
  copyFileSync(join(source, 'viewer.js'), join(target, 'viewer.js'));
  return target;
}
