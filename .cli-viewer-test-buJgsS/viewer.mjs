var __create = Object.create;
var __defProp = Object.defineProperty;
var __getOwnPropDesc = Object.getOwnPropertyDescriptor;
var __getOwnPropNames = Object.getOwnPropertyNames;
var __getProtoOf = Object.getPrototypeOf;
var __hasOwnProp = Object.prototype.hasOwnProperty;
var __require = /* @__PURE__ */ ((x) => typeof require !== "undefined" ? require : typeof Proxy !== "undefined" ? new Proxy(x, {
  get: (a, b) => (typeof require !== "undefined" ? require : a)[b]
}) : x)(function(x) {
  if (typeof require !== "undefined") return require.apply(this, arguments);
  throw Error('Dynamic require of "' + x + '" is not supported');
});
var __commonJS = (cb, mod) => function __require2() {
  try {
    return mod || (0, cb[__getOwnPropNames(cb)[0]])((mod = { exports: {} }).exports, mod), mod.exports;
  } catch (e) {
    throw mod = 0, e;
  }
};
var __copyProps = (to, from, except, desc) => {
  if (from && typeof from === "object" || typeof from === "function") {
    for (let key of __getOwnPropNames(from))
      if (!__hasOwnProp.call(to, key) && key !== except)
        __defProp(to, key, { get: () => from[key], enumerable: !(desc = __getOwnPropDesc(from, key)) || desc.enumerable });
  }
  return to;
};
var __toESM = (mod, isNodeMode, target) => (target = mod != null ? __create(__getProtoOf(mod)) : {}, __copyProps(
  // If the importer is in node compatibility mode or this is not an ESM
  // file that has been converted to a CommonJS file using a Babel-
  // compatible transform (i.e. "__esModule" has not been set), then set
  // "default" to the CommonJS "module.exports" for node compatibility.
  isNodeMode || !mod || !mod.__esModule ? __defProp(target, "default", { value: mod, enumerable: true }) : target,
  mod
));

// node_modules/@vercel/detect-agent/dist/index.js
var require_dist = __commonJS({
  "node_modules/@vercel/detect-agent/dist/index.js"(exports, module) {
    "use strict";
    var __defProp2 = Object.defineProperty;
    var __getOwnPropDesc2 = Object.getOwnPropertyDescriptor;
    var __getOwnPropNames2 = Object.getOwnPropertyNames;
    var __hasOwnProp2 = Object.prototype.hasOwnProperty;
    var __export = (target, all) => {
      for (var name in all)
        __defProp2(target, name, { get: all[name], enumerable: true });
    };
    var __copyProps2 = (to, from, except, desc) => {
      if (from && typeof from === "object" || typeof from === "function") {
        for (let key of __getOwnPropNames2(from))
          if (!__hasOwnProp2.call(to, key) && key !== except)
            __defProp2(to, key, { get: () => from[key], enumerable: !(desc = __getOwnPropDesc2(from, key)) || desc.enumerable });
      }
      return to;
    };
    var __toCommonJS = (mod) => __copyProps2(__defProp2({}, "__esModule", { value: true }), mod);
    var src_exports = {};
    __export(src_exports, {
      KNOWN_AGENTS: () => KNOWN_AGENTS,
      determineAgent: () => determineAgent2
    });
    module.exports = __toCommonJS(src_exports);
    var import_promises = __require("node:fs/promises");
    var import_node_fs2 = __require("node:fs");
    var DEVIN_LOCAL_PATH = "/opt/.devin";
    var CURSOR = "cursor";
    var CURSOR_CLI = "cursor-cli";
    var CLAUDE = "claude";
    var COWORK = "cowork";
    var DEVIN = "devin";
    var REPLIT = "replit";
    var GEMINI = "gemini";
    var CODEX = "codex";
    var ANTIGRAVITY = "antigravity";
    var AUGMENT_CLI = "augment-cli";
    var OPENCODE = "opencode";
    var GITHUB_COPILOT = "github-copilot";
    var GITHUB_COPILOT_CLI = "github-copilot-cli";
    var V0 = "v0";
    var FX = "fx";
    var EVE = "eve";
    var KNOWN_AGENTS = {
      CURSOR,
      CURSOR_CLI,
      CLAUDE,
      COWORK,
      DEVIN,
      REPLIT,
      GEMINI,
      CODEX,
      ANTIGRAVITY,
      AUGMENT_CLI,
      OPENCODE,
      GITHUB_COPILOT,
      V0,
      FX,
      EVE
    };
    async function determineAgent2() {
      if (process.env.AI_AGENT) {
        const name = process.env.AI_AGENT.trim();
        if (name) {
          if (name === GITHUB_COPILOT || name === GITHUB_COPILOT_CLI) {
            return {
              isAgent: true,
              agent: { name: GITHUB_COPILOT }
            };
          }
          if (name === V0) {
            return {
              isAgent: true,
              agent: { name: V0 }
            };
          }
          return {
            isAgent: true,
            agent: { name }
          };
        }
      }
      if (process.env.CURSOR_TRACE_ID) {
        return { isAgent: true, agent: { name: CURSOR } };
      }
      if (process.env.CURSOR_AGENT || process.env.CURSOR_EXTENSION_HOST_ROLE === "agent-exec") {
        return { isAgent: true, agent: { name: CURSOR_CLI } };
      }
      if (process.env.GEMINI_CLI) {
        return { isAgent: true, agent: { name: GEMINI } };
      }
      if (process.env.CODEX_SANDBOX || process.env.CODEX_CI || process.env.CODEX_THREAD_ID) {
        return { isAgent: true, agent: { name: CODEX } };
      }
      if (process.env.ANTIGRAVITY_AGENT) {
        return { isAgent: true, agent: { name: ANTIGRAVITY } };
      }
      if (process.env.AUGMENT_AGENT) {
        return { isAgent: true, agent: { name: AUGMENT_CLI } };
      }
      if (process.env.OPENCODE === "1" || process.env.OPENCODE_CLIENT) {
        return { isAgent: true, agent: { name: OPENCODE } };
      }
      if (process.env.CLAUDECODE || process.env.CLAUDE_CODE) {
        if (process.env.CLAUDE_CODE_IS_COWORK) {
          return { isAgent: true, agent: { name: COWORK } };
        }
        return { isAgent: true, agent: { name: CLAUDE } };
      }
      if (process.env.REPL_ID) {
        return { isAgent: true, agent: { name: REPLIT } };
      }
      if (process.env.COPILOT_MODEL || process.env.COPILOT_ALLOW_ALL || process.env.COPILOT_GITHUB_TOKEN) {
        return { isAgent: true, agent: { name: GITHUB_COPILOT } };
      }
      try {
        await (0, import_promises.access)(DEVIN_LOCAL_PATH, import_node_fs2.constants.F_OK);
        return { isAgent: true, agent: { name: DEVIN } };
      } catch (_error) {
      }
      return { isAgent: false, agent: void 0 };
    }
  }
});

// src/cli/host/viewer.ts
import { copyFileSync, mkdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { extname, join } from "node:path";

// src/cli/mode.ts
var import_detect_agent = __toESM(require_dist(), 1);
var detection = await (0, import_detect_agent.determineAgent)();
var override = process.env.SCREEN_RELAY_AGENT;
var agent = override === "1" ? true : override === "0" ? false : detection.isAgent;

// src/protocol/errors.ts
var ERROR_REASONS = {
  invalid_input: { class: "usage", code: "INVALID_ARGUMENT", exitCode: 2 },
  invalid_option: { class: "usage", code: "INVALID_ARGUMENT", exitCode: 2 },
  unknown_command: { class: "usage", code: "INVALID_ARGUMENT", exitCode: 2 },
  missing_input: { class: "missing_input", code: "INVALID_ARGUMENT", exitCode: 2 },
  missing_command: { class: "missing_input", code: "INVALID_ARGUMENT", exitCode: 2 },
  not_found: { class: "not_found", code: "NOT_FOUND", exitCode: 1 },
  not_running: { class: "not_found", code: "NOT_FOUND", exitCode: 1 },
  already_running: { class: "conflict", code: "BUSY", exitCode: 1 },
  port_in_use: { class: "conflict", code: "BUSY", exitCode: 1 },
  busy: { class: "conflict", code: "BUSY", exitCode: 1 },
  control_taken: { class: "conflict", code: "BUSY", exitCode: 1 },
  unreachable: { class: "network", code: "NETWORK_ERROR", exitCode: 1 },
  timeout: { class: "network", code: "TIMEOUT", exitCode: 1 },
  disconnected: { class: "network", code: "DISCONNECTED", exitCode: 1 },
  unauthorized: { class: "permission", code: "UNAUTHORIZED", exitCode: 1 },
  forbidden: { class: "permission", code: "UNAUTHORIZED", exitCode: 1 },
  unsupported_input: { class: "platform", code: "UNSUPPORTED", exitCode: 1 },
  unsupported_platform: { class: "platform", code: "UNSUPPORTED", exitCode: 1 },
  clipboard_unavailable: { class: "platform", code: "UNSUPPORTED", exitCode: 1 },
  missing_dependency: { class: "platform", code: "UNSUPPORTED", exitCode: 1 },
  component_failed: { class: "platform", code: "HTTP_ERROR", exitCode: 1 },
  spawn_failed: { class: "platform", code: "IO_ERROR", exitCode: 1 },
  io_error: { class: "platform", code: "IO_ERROR", exitCode: 1 },
  protocol_error: { class: "platform", code: "PROTOCOL_ERROR", exitCode: 1 },
  invalid_config: { class: "config", code: "CONFIG_ERROR", exitCode: 1 },
  internal: { class: "bug", code: "INTERNAL", exitCode: 1 },
  canceled: { class: "canceled", code: "CANCELED", exitCode: 130 }
};
var LEGACY_REASONS = {
  INVALID_ARGUMENT: "invalid_input",
  NOT_FOUND: "not_found",
  BUSY: "busy",
  NETWORK_ERROR: "unreachable",
  TIMEOUT: "timeout",
  DISCONNECTED: "disconnected",
  UNAUTHORIZED: "unauthorized",
  UNSUPPORTED: "unsupported_input",
  HTTP_ERROR: "component_failed",
  IO_ERROR: "io_error",
  PROTOCOL_ERROR: "protocol_error",
  CONFIG_ERROR: "invalid_config",
  INTERNAL: "internal",
  CANCELED: "canceled"
};
var RelayError = class extends Error {
  code;
  reason;
  class;
  exitCode;
  hint;
  data;
  next;
  status;
  label;
  constructor(reason, message, options = {}) {
    super(message);
    this.name = "RelayError";
    this.reason = Object.hasOwn(ERROR_REASONS, reason) ? reason : Object.hasOwn(LEGACY_REASONS, reason) ? LEGACY_REASONS[reason] : "internal";
    const definition = ERROR_REASONS[this.reason];
    this.code = definition.code;
    this.class = definition.class;
    this.exitCode = definition.exitCode;
    const details = typeof options === "string" ? { hint: options } : options;
    this.hint = details.hint;
    this.data = details.data;
    this.next = details.next;
    this.label = details.label;
    this.status = details.status ?? "error";
  }
};

// src/cli/output.ts
var Failure = class extends RelayError {
  constructor(code, message, hint = "", extra = {}, options = {}) {
    const errorClass = ERROR_REASONS[code]?.class;
    super(code, message, {
      status: errorClass === "usage" || errorClass === "missing_input" ? "action_required" : "error",
      ...options,
      hint,
      data: extra
    });
    this.name = "Failure";
  }
  payload() {
    return { reason: this.reason, message: this.message, ...this.hint ? { hint: this.hint } : {}, ...this.data };
  }
};

// src/cli/host/viewer.ts
var MAX_VIEWER_ICON_BYTES = 64 * 1024;
var ICON_TYPES = { ".svg": "image/svg+xml", ".png": "image/png", ".ico": "image/x-icon", ".webp": "image/webp" };
function escapeHtml(text) {
  return text.replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]);
}
function iconDataUrl(file) {
  const type = ICON_TYPES[extname(file).toLowerCase()];
  if (!type) throw new Failure("invalid_input", `viewer.icon must be an .svg, .png, .ico or .webp file: ${file}`);
  let size2;
  try {
    size2 = statSync(file).size;
  } catch {
    throw new Failure("invalid_input", `viewer.icon not found: ${file}`, "Set viewer.icon to a readable file.");
  }
  if (size2 > MAX_VIEWER_ICON_BYTES) throw new Failure("invalid_input", `viewer.icon is ${size2} bytes; at most ${MAX_VIEWER_ICON_BYTES} are allowed`);
  return `data:${type};base64,${readFileSync(file).toString("base64")}`;
}
function brandViewerHtml(html, title, icon) {
  let page = html;
  if (title) page = page.replace(/<title>[^<]*<\/title>/, `<title>${escapeHtml(title)}</title>`);
  if (icon) page = page.replace(/<link rel="icon"[^>]*>/, `<link rel="icon" href="${escapeHtml(icon)}">`);
  return page;
}
function brandedViewer(source, sessionDir, title, iconFile) {
  const target = join(sessionDir, "viewer");
  mkdirSync(target, { recursive: true, mode: 448 });
  const icon = iconFile ? iconDataUrl(iconFile) : null;
  writeFileSync(join(target, "index.html"), brandViewerHtml(readFileSync(join(source, "index.html"), "utf8"), title, icon), { mode: 384 });
  copyFileSync(join(source, "viewer.js"), join(target, "viewer.js"));
  return target;
}
export {
  MAX_VIEWER_ICON_BYTES,
  brandViewerHtml,
  brandedViewer,
  iconDataUrl
};
