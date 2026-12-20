import { readFile } from "node:fs/promises";

function replaceOnce(source: string, before: string, after: string): string {
  if (source.split(before).length !== 2) {
    throw new Error("Viewer build changed; update the MCP App adapter before serving it.");
  }
  return source.replace(before, () => after);
}

export async function directViewer(origin: string): Promise<string> {
  const [html, bundle, bridge] = await Promise.all([
    readFile(new URL("../../dist/viewer/index.html", import.meta.url), "utf8"),
    readFile(new URL("../../dist/viewer/viewer.js", import.meta.url), "utf8"),
    readFile(new URL("./direct-ui.js", import.meta.url), "utf8"),
  ]);
  const bootstrap = `
const relayOrigin = ${JSON.stringify(origin).replaceAll("<", "\\u003c")};
function startViewer(stream) {
  const fetch = (path, options) => window.fetch(new URL(path, stream.url), options);
  let replaceScopedCredential;
  window.__RELAY_EMBED__ = {
    url: stream.url,
    token: stream.token ?? "",
    scope: stream.scope,
    onReady(replace) { replaceScopedCredential = (token) => replace(token, stream.scope); },
  };
  try {
    ${bundle}
  } finally {
    delete window.__RELAY_EMBED__;
  }
  return replaceScopedCredential;
}
${bridge}`;
  return replaceOnce(html, '<script src="viewer.js"></script>',
    `<style>html, body { height: 640px; } #relay-connection:not([hidden]), #relay-expiry:not([hidden]) { position: fixed; bottom: 0; left: 0; right: 0; z-index: 10000; padding: 12px; background: #222; color: #fff; } #relay-connection:not([hidden]) { top: 50%; bottom: auto; left: 10%; right: 10%; transform: translateY(-50%); text-align: center; pointer-events: none; }</style>
<div id="relay-connection" role="status" aria-live="polite" hidden></div>
<div id="relay-expiry" role="status" hidden></div>
<script>${bootstrap.replaceAll("</script", "<\\/script")}</script>`);
}
