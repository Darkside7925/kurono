// the thread pool allocates and frees while the main thread spawns: what claude does in its first second.
const fs = require("fs"), zlib = require("zlib"), crypto = require("crypto"), cp = require("child_process");
const T = +(process.argv[2] || 1500), t0 = Date.now(); let ops = 0, sp = 0, stop = false;
const dirs = ["/", "/etc", "/system", "/usr", "/tmp", "/home/user", "/proc"];
async function files() { while (!stop) { for (const d of dirs) { try { const l = await fs.promises.readdir(d); await Promise.all(l.slice(0, 12).map(f => fs.promises.stat(d + "/" + f).then(s => s.isFile() && s.size < 200000 ? fs.promises.readFile(d + "/" + f) : 0).catch(() => 0))); ops += l.length; } catch {} } } }
async function gz() { const b = Buffer.alloc(60000, "kurono " + Math.random()); while (!stop) { await new Promise(r => zlib.gzip(b, (e, z) => zlib.gunzip(z, () => r()))); ops++; } }
async function kdf() { while (!stop) { await new Promise(r => crypto.pbkdf2("a", "b", 300, 64, "sha512", () => r())); ops++; } }
async function spawn() { while (!stop) { await new Promise(r => { try { const p = cp.spawn(sp % 2 ? "/no/such/program" : "true", [], { stdio: ["ignore", "pipe", "pipe"] }); p.on("error", r); p.on("close", r); } catch { r(); } }); sp++; } }
for (let i = 0; i < 4; i++) files(); for (let i = 0; i < 4; i++) { gz(); kdf(); } spawn();
setTimeout(() => { stop = true; setTimeout(() => { console.log("JS ok ops=" + ops + " spawns=" + sp + " ms=" + (Date.now() - t0)); process.exit(0); }, 200); }, T);
