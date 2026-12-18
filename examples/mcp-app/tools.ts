import type { McpServer } from "@modelcontextprotocol/server";
import { registerAppTool } from "@modelcontextprotocol/ext-apps/server";
import { z } from "zod";
import { createClient } from "../../dist/sdk/index.js";
import { originOf, ownerToken, VIEWER_SCOPE } from "./config.ts";
import { runInSandbox } from "./sandbox.ts";
import { RESOURCE_URI } from "./viewer.ts";

interface ActiveGrant {
  id: string;
  token: string;
  scope: "watch" | "control";
  expiresAt: number;
  refreshAt: number;
  revokeUntil: number;
}

const GRANT_TTL_SECONDS = 3600;
const REFRESH_LEAD_MS = 120_000;

async function mintGrant(origin: URL, owner: string, scope: "watch" | "control"): Promise<ActiveGrant> {
  const startedAt = Date.now();
  const client = createClient({ url: origin.href, token: owner, timeout: 10_000 });
  const issued = await client.grants.create(scope, { ttl: GRANT_TTL_SECONDS });
  if (
    issued.scope !== scope ||
    !issued.token ||
    !/^[0-9a-f]{64}$/.test(issued.token) ||
    issued.token === owner ||
    !Number.isInteger(issued.expires_in) ||
    issued.expires_in < 1 ||
    issued.expires_in > GRANT_TTL_SECONDS
  ) {
    await client.grants.revoke(issued.id).catch(() => {});
    throw new Error("The relay returned an invalid viewer grant.");
  }
  const ttlMs = issued.expires_in * 1000;
  const expiresAt = startedAt + ttlMs;
  if (expiresAt <= Date.now()) {
    await client.grants.revoke(issued.id).catch(() => {});
    throw new Error("The viewer grant expired before it could be used. Call open_desktop again.");
  }
  return {
    id: issued.id,
    token: issued.token,
    scope,
    expiresAt,
    refreshAt: startedAt + Math.max(1000, ttlMs - REFRESH_LEAD_MS),
    revokeUntil: Date.now() + ttlMs + 5000,
  };
}

/** Registers the desktop, screenshot, and automation tools on a server. */
export function registerTools(server: McpServer): () => Promise<void> {
  let sessionUrl: string | undefined;
  let grant: ActiveGrant | undefined;
  let pendingGrant: Promise<ActiveGrant> | undefined;
  let closing: Promise<void> | undefined;
  let closed = false;
  const owned = new Map<string, { origin: URL; owner: string; revokeUntil: number }>();

  registerAppTool(
    server,
    "open_desktop",
    {
      title: "Open desktop",
      description: "Request a screen-relay viewer in the chat. The viewer reports its own connection status.",
      inputSchema: z.object({
        url: z.string().describe("screen-relay viewer URL, for example http://localhost:18080/"),
      }),
      _meta: { ui: { resourceUri: RESOURCE_URI } },
    },
    async ({ url }) => {
      if (closed) throw new Error("The MCP session is closed.");
      const viewer = originOf(url);
      if (!grant || grant.refreshAt <= Date.now()) {
        const owner = ownerToken();
        const pending = pendingGrant ??= mintGrant(viewer, owner, VIEWER_SCOPE).then((issued) => {
          for (const [id, item] of owned) if (item.revokeUntil <= Date.now()) owned.delete(id);
          owned.set(issued.id, { origin: viewer, owner, revokeUntil: issued.revokeUntil });
          return issued;
        });
        try {
          grant = await pending;
        } finally {
          if (pendingGrant === pending) pendingGrant = undefined;
        }
      }
      if (closed) throw new Error("The MCP session is closed.");
      sessionUrl = viewer.href;
      return {
        content: [{ type: "text", text: "Viewer access is ready. The inline viewer still needs to connect. Look for Live in the viewer, or use desktop_screenshot for a still image." }],
        _meta: { "relay/viewer": { url: viewer.href, token: grant.token, scope: grant.scope, expiresAt: grant.expiresAt } },
      };
    },
  );

  server.registerTool(
    "desktop_screenshot",
    {
      title: "Desktop screenshot",
      description: "Capture the desktop from the last open_desktop session.",
    },
    async () => {
      if (!sessionUrl) throw new Error("Call open_desktop first");
      const png = await createClient({ url: sessionUrl, token: ownerToken() }).screenshot();
      return {
        content: [{ type: "image", data: Buffer.from(png).toString("base64"), mimeType: "image/png" }],
      };
    },
  );

  server.registerTool(
    "desktop_action",
    {
      title: "Desktop action",
      description: "Run an agent-desktop command against the screen-relay desktop, for example [\"snapshot\"].",
      inputSchema: z.object({
        args: z.array(z.string()).describe("Arguments for agent-desktop"),
      }),
    },
    async ({ args }) => runInSandbox("agent-desktop", args),
  );

  server.registerTool(
    "browser_action",
    {
      title: "Browser action",
      description: "Run an agent-browser command inside the screen-relay sandbox, for example [\"open\", \"https://example.com\"].",
      inputSchema: z.object({
        args: z.array(z.string()).describe("Arguments for agent-browser"),
      }),
    },
    async ({ args }) => runInSandbox("/vercel/relay/node_modules/.bin/agent-browser", args),
  );

  return () => {
    if (closing) return closing;
    closed = true;
    closing = (async () => {
      await pendingGrant?.catch(() => {});
      await Promise.all([...owned].map(async ([id, item]) => {
        try {
          await createClient({ url: item.origin.href, token: item.owner, timeout: 5000 }).grants.revoke(id);
        } catch (error) {
          console.error(`Failed to revoke MCP viewer grant ${id}:`, error instanceof Error ? error.message : String(error));
        }
      }));
      owned.clear();
      grant = undefined;
    })();
    return closing;
  };
}
