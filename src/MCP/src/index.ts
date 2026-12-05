import { Server } from "@modelcontextprotocol/sdk/server/index.js";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import {
  CallToolRequestSchema,
  ListToolsRequestSchema,
} from "@modelcontextprotocol/sdk/types.js";
import * as net from "net";
import * as fs from "fs";
import * as path from "path";
import * as os from "os";

const OP = {
  PING:           0x01,
  EXECUTE:        0x10,
  EXECUTE_ASYNC:  0x11,
  EVAL:           0x12,
  ABORT:          0x13,
  SAVE_SCRIPT:    0x20,
  LOAD_SCRIPT:    0x21,
  LIST_SCRIPTS:   0x22,
  DELETE_SCRIPT:  0x23,
  SET_AUTOEXEC:   0x24,
  GET_AUTOEXEC:   0x25,
  CLEAR_AUTOEXEC: 0x26,
  TESTUNC:        0x30,
  TESTEXISTING:   0x31,
  RUN_UNC_SUITE:  0x32,
  TEST_CUSTOM:    0x33,
  LISTFUNCS:      0x34,
  DECOMPILE:      0x35,
  GET_GLOBALS:    0x40,
  GET_IDENTITY:   0x41,
  GET_CACHE_STATS:0x42,
  HOOK_CLOSURE:   0x50,
  UNHOOK_CLOSURE: 0x51,
  LIST_HOOKS:     0x52,
  RSPY_START:     0x60,
  RSPY_STOP:      0x61,
  RSPY_FLUSH:     0x62,
  FIRE_REMOTE:    0x70,
  FIRE_REMOTE_ALL:0x71,
  READ_WORKSPACE: 0x80,
  READ_INSTANCE:  0x81,
  READ_SCRIPTS:   0x82,
  GET_LOGS:       0x90,
} as const;

function readToken(): Buffer {
  const tokenPath = path.join(os.homedir(), "AppData", "Local", "Orion", "port.token");
  return fs.readFileSync(tokenPath);
}

function sendOp(opcode: number, payload: Record<string, unknown> | string = {}): Promise<unknown> {
  return new Promise((resolve, reject) => {
    let token: Buffer;
    try {
      token = readToken();
    } catch {
      reject(new Error("Orion is not running (token file missing)"));
      return;
    }

    const payloadStr  = typeof payload === "string" ? payload : JSON.stringify(payload);
    const payloadBuf  = Buffer.from(payloadStr, "utf8");
    const lenBuf      = Buffer.alloc(4);
    lenBuf.writeUInt32BE(payloadBuf.length, 0);

    const socket = net.createConnection({ host: "127.0.0.1", port: 6969 }, () => {
      socket.write(token);
      socket.write(Buffer.from([opcode]));
      socket.write(lenBuf);
      if (payloadBuf.length > 0) socket.write(payloadBuf);
    });

    const chunks: Buffer[] = [];
    socket.on("data", (chunk) => chunks.push(chunk));
    socket.on("end", () => {
      const data = Buffer.concat(chunks);
      if (data.length < 5) { reject(new Error("short response")); return; }
      const responseLen = data.readUInt32BE(1);
      const json        = data.subarray(5, 5 + responseLen).toString("utf8");
      try { resolve(JSON.parse(json)); } catch { resolve(json); }
    });
    socket.on("error", reject);
    socket.setTimeout(12000, () => { socket.destroy(); reject(new Error("connection timeout")); });
  });
}

const server = new Server(
  { name: "orion", version: "1.0.0" },
  { capabilities: { tools: {} } }
);

server.setRequestHandler(ListToolsRequestSchema, async () => ({
  tools: [
    {
      name: "ping",
      description: "Check if Orion is running",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "execute",
      description: "Execute a Luau script and wait for it to be queued",
      inputSchema: {
        type: "object",
        properties: { script: { type: "string" } },
        required: ["script"],
      },
    },
    {
      name: "execute_async",
      description: "Fire a Luau script and return immediately",
      inputSchema: {
        type: "object",
        properties: { script: { type: "string" } },
        required: ["script"],
      },
    },
    {
      name: "eval",
      description: "Evaluate a Luau expression and return its value",
      inputSchema: {
        type: "object",
        properties: { script: { type: "string" } },
        required: ["script"],
      },
    },
    {
      name: "save_script",
      description: "Save a named script to disk",
      inputSchema: {
        type: "object",
        properties: {
          name:   { type: "string" },
          script: { type: "string" },
        },
        required: ["name", "script"],
      },
    },
    {
      name: "load_script",
      description: "Load a saved script by name",
      inputSchema: {
        type: "object",
        properties: { name: { type: "string" } },
        required: ["name"],
      },
    },
    {
      name: "list_scripts",
      description: "List all saved scripts",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "delete_script",
      description: "Delete a saved script by name",
      inputSchema: {
        type: "object",
        properties: { name: { type: "string" } },
        required: ["name"],
      },
    },
    {
      name: "set_autoexec",
      description: "Set the autoexec script that runs on attach",
      inputSchema: {
        type: "object",
        properties: { script: { type: "string" } },
        required: ["script"],
      },
    },
    {
      name: "get_autoexec",
      description: "Get the current autoexec script",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "clear_autoexec",
      description: "Clear the autoexec script",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "testunc",
      description: "Test if a UNC function exists in the executor environment",
      inputSchema: {
        type: "object",
        properties: { function: { type: "string" } },
        required: ["function"],
      },
    },
    {
      name: "testexisting",
      description: "Test a list of functions for existence",
      inputSchema: {
        type: "object",
        properties: { functions: { type: "array", items: { type: "string" } } },
        required: ["functions"],
      },
    },
    {
      name: "run_unc_suite",
      description: "Run the full UNC compatibility suite and return pass/fail for each function",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "test_custom",
      description: "Test an arbitrary Luau expression for truthiness",
      inputSchema: {
        type: "object",
        properties: { expression: { type: "string" } },
        required: ["expression"],
      },
    },
    {
      name: "listfuncs",
      description: "List all functions available in the executor global environment",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "decompile",
      description: "Decompile a script instance by its game path",
      inputSchema: {
        type: "object",
        properties: { path: { type: "string" } },
        required: ["path"],
      },
    },
    {
      name: "get_globals",
      description: "Dump the executor global environment as a key-value map",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "get_identity",
      description: "Get executor identity and capability level",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "hook_closure",
      description: "Hook a function by its global path with a custom Luau hook",
      inputSchema: {
        type: "object",
        properties: {
          target: { type: "string", description: "Dot-separated global path e.g. game.Players.LocalPlayer.Character.Humanoid.TakeDamage" },
          hook:   { type: "string", description: "Luau source for the hook function. Receives 'original' as an upvalue." },
        },
        required: ["target", "hook"],
      },
    },
    {
      name: "unhook_closure",
      description: "Unhook a previously hooked function",
      inputSchema: {
        type: "object",
        properties: { target: { type: "string" } },
        required: ["target"],
      },
    },
    {
      name: "list_hooks",
      description: "List all currently active hooks",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "rspy_start",
      description: "Start the remote spy — hooks all RemoteEvent and RemoteFunction fire methods",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "rspy_stop",
      description: "Stop the remote spy",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "rspy_flush",
      description: "Flush and return all captured remote events since last flush",
      inputSchema: { type: "object", properties: {} },
    },
    {
      name: "fire_remote",
      description: "Fire a specific RemoteEvent or RemoteFunction by its game path",
      inputSchema: {
        type: "object",
        properties: {
          path: { type: "string", description: "Dot-separated path from game e.g. ReplicatedStorage.Remotes.BuyItem" },
          args: { type: "string", description: "Luau expression for args e.g. 'sword', 100" },
        },
        required: ["path"],
      },
    },
    {
      name: "fire_remote_all",
      description: "Fire all remotes of a given class with the same args",
      inputSchema: {
        type: "object",
        properties: {
          class: { type: "string", description: "RemoteEvent | RemoteFunction | UnreliableRemoteEvent" },
          args:  { type: "string", description: "Luau expression for args" },
        },
        required: ["class"],
      },
    },
    {
      name: "read_workspace",
      description: "Read the workspace instance tree as JSON",
      inputSchema: {
        type: "object",
        properties: {
          path:  { type: "string", description: "Root path e.g. Workspace or ReplicatedStorage" },
          depth: { type: "number", description: "Max recursion depth (default 2)" },
        },
      },
    },
    {
      name: "read_instance",
      description: "Read a specific instance by its game path",
      inputSchema: {
        type: "object",
        properties: { path: { type: "string" } },
        required: ["path"],
      },
    },
    {
      name: "read_scripts",
      description: "Find and decompile all Script, LocalScript, and ModuleScript instances in the game",
      inputSchema: { type: "object", properties: {} },
    },
  ],
}));

server.setRequestHandler(CallToolRequestSchema, async (req) => {
  const { name, arguments: args = {} } = req.params;
  const a = args as Record<string, unknown>;

  let result: unknown;

  switch (name) {
    case "ping":           result = await sendOp(OP.PING, {}); break;
    case "execute":        result = await sendOp(OP.EXECUTE, { script: a.script }); break;
    case "execute_async":  result = await sendOp(OP.EXECUTE_ASYNC, { script: a.script }); break;
    case "eval":           result = await sendOp(OP.EVAL, { script: a.script }); break;
    case "save_script":    result = await sendOp(OP.SAVE_SCRIPT, { name: a.name, script: a.script }); break;
    case "load_script":    result = await sendOp(OP.LOAD_SCRIPT, { name: a.name }); break;
    case "list_scripts":   result = await sendOp(OP.LIST_SCRIPTS, {}); break;
    case "delete_script":  result = await sendOp(OP.DELETE_SCRIPT, { name: a.name }); break;
    case "set_autoexec":   result = await sendOp(OP.SET_AUTOEXEC, { script: a.script }); break;
    case "get_autoexec":   result = await sendOp(OP.GET_AUTOEXEC, {}); break;
    case "clear_autoexec": result = await sendOp(OP.CLEAR_AUTOEXEC, {}); break;
    case "testunc":        result = await sendOp(OP.TESTUNC, { function: a.function }); break;
    case "testexisting":   result = await sendOp(OP.TESTEXISTING, { functions: JSON.stringify(a.functions) }); break;
    case "run_unc_suite":  result = await sendOp(OP.RUN_UNC_SUITE, {}); break;
    case "test_custom":    result = await sendOp(OP.TEST_CUSTOM, { expression: a.expression }); break;
    case "listfuncs":      result = await sendOp(OP.LISTFUNCS, {}); break;
    case "decompile":      result = await sendOp(OP.DECOMPILE, { path: a.path }); break;
    case "get_globals":    result = await sendOp(OP.GET_GLOBALS, {}); break;
    case "get_identity":   result = await sendOp(OP.GET_IDENTITY, {}); break;
    case "hook_closure":   result = await sendOp(OP.HOOK_CLOSURE, { target: a.target, hook: a.hook }); break;
    case "unhook_closure": result = await sendOp(OP.UNHOOK_CLOSURE, { target: a.target }); break;
    case "list_hooks":     result = await sendOp(OP.LIST_HOOKS, {}); break;
    case "rspy_start":     result = await sendOp(OP.RSPY_START, {}); break;
    case "rspy_stop":      result = await sendOp(OP.RSPY_STOP, {}); break;
    case "rspy_flush":     result = await sendOp(OP.RSPY_FLUSH, {}); break;
    case "fire_remote":    result = await sendOp(OP.FIRE_REMOTE, { path: a.path, args: a.args ?? "" }); break;
    case "fire_remote_all":result = await sendOp(OP.FIRE_REMOTE_ALL, { class: a.class, args: a.args ?? "" }); break;
    case "read_workspace": result = await sendOp(OP.READ_WORKSPACE, { path: a.path ?? "Workspace", depth: a.depth ?? 2 }); break;
    case "read_instance":  result = await sendOp(OP.READ_INSTANCE, { path: a.path }); break;
    case "read_scripts":   result = await sendOp(OP.READ_SCRIPTS, {}); break;
    default:
      return { content: [{ type: "text", text: `unknown tool: ${name}` }], isError: true };
  }

  return {
    content: [{ type: "text", text: JSON.stringify(result, null, 2) }],
  };
});

const transport = new StdioServerTransport();
await server.connect(transport);
