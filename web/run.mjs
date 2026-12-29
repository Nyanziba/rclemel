// Runs one node of main.mjs on Node 22+ (global WebSocket), as index.html does in a browser:
//   node run.mjs <listener|talker|add_server|add_client> <rosbridge url> [a b] [--for <ms>]
// `--for` shuts the node down after that long, as the page's Stop button does. Prints how it ended.
import { readdirSync } from "node:fs";
import { fileURLToPath } from "node:url";

const js = new URL("./target/emela/js/", import.meta.url);
const pomes = fileURLToPath(new URL("emela_pomes/github.com/Nyanziba/", js));
const root = readdirSync(pomes).find((d) => d.startsWith("rclemela@"));
const app = await import(new URL("main.mjs", js));
const bridge = await import(new URL(`emela_pomes/github.com/Nyanziba/${root}/rcl/rosbridge.mjs`, js));

const args = process.argv.slice(2);
const forAt = args.indexOf("--for");
const forMs = forAt >= 0 ? Number(args.splice(forAt, 2)[1]) : 0;
const [node, url, ...rest] = args;
if (forMs > 0) setTimeout(bridge.shutdownAll, forMs);
const ended = await app[node](url, ...rest.map(Number));
console.log(`[${node}] ${ended}`);
