// Serves the web page, and runs update.py when its button is pressed, at most once every 15 minutes. See README.md.
// Nothing a visitor sends is used: the method and address are compared with the fixed ones below, and the rest is never read.
import { spawn } from "node:child_process";
import { open, readFile, stat } from "node:fs/promises";
import http from "node:http";
import path from "node:path";

const HERE = import.meta.dirname;
const DATA = path.join(HERE, "data");
const HOST = process.env.EXTSCAN_HOST || "127.0.0.1";
const PORT = Number(process.env.EXTSCAN_PORT || 8091);
const BETWEEN_UPDATES = 15 * 60 * 1000;
const LONGEST_UPDATE = 10 * 60 * 1000;

let running = false;
let failed = false;
let lastStart = 0;

async function update() {
    let log;
    try {
        log = await open(path.join(DATA, "update.log"), "w");
        const code = await new Promise((resolve, reject) => {
            const child = spawn("python3", [path.join(HERE, "update.py")], {
                stdio: ["ignore", log.fd, log.fd], timeout: LONGEST_UPDATE,
            });
            child.on("error", reject);
            child.on("exit", resolve);
        });
        failed = code !== 0;
    } catch (e) {
        console.error(e);
        failed = true;
    } finally {
        running = false;
        await log?.close();
    }
    console.log(new Date().toISOString(), failed ? "update failed, see data/update.log" : "updated");
}

function status() {
    return { running, failed, wait: Math.max(0, lastStart + BETWEEN_UPDATES - Date.now()) };
}
function sendJson(res, code, value) {
    res.writeHead(code, { "Content-Type": "application/json", "Cache-Control": "no-store" });
    res.end(JSON.stringify(value));
}

/** The only files there are, by their address: an address is looked up here and never made into a path. */
async function files() {
    const json = name => [`/data/${name}.json`, { file: path.join(DATA, name + ".json"), type: "application/json" }];
    const disks = JSON.parse(await readFile(path.join(DATA, "disks.json"), "utf8"));
    return new Map([
        ["/", { file: path.join(HERE, "index.html"), type: "text/html; charset=utf-8" }],
        json("disks"), json("space"), ...disks.map(d => json(d.id)),
    ]);
}

async function answer(req, res) {
    if (req.method === "POST" && req.url === "/update") {
        const start = !running && status().wait === 0;
        if (start) {
            running = true;
            lastStart = Date.now();
            update().catch(e => console.error(e));
        }
        return sendJson(res, start ? 202 : 429, status());
    }
    if (req.method !== "GET") return sendJson(res, 405, { error: "not allowed" });
    if (req.url === "/status") return sendJson(res, 200, status());
    const found = (await files()).get(req.url);
    if (!found) return sendJson(res, 404, { error: "not found" });
    const [body, info] = await Promise.all([readFile(found.file), stat(found.file)]);
    res.writeHead(200, {
        "Content-Type": found.type, "Content-Length": body.length, "Cache-Control": "no-cache",
        "Last-Modified": info.mtime.toUTCString(), "X-Content-Type-Options": "nosniff",
    });
    res.end(body);
}

// A restart does not give a new turn: space.json is written at the end of every update.
try {
    lastStart = (await stat(path.join(DATA, "space.json"))).mtimeMs;
} catch (e) {
    if (e.code !== "ENOENT") throw e;
}
http.createServer((req, res) => {
    answer(req, res).catch(e => {
        console.error(e);
        if (res.headersSent) res.destroy();
        else sendJson(res, 500, { error: "failed, see the server's log" });
    });
}).listen(PORT, HOST, () => console.log(`http://${HOST}:${PORT}/`));
