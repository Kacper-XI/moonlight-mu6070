// Builds the Native Client module without make/Docker, using Samsung's NaCl SDK (pepper_63).
//
//   node tools/build-native.mjs [--diag] [--no-x64]
//
// Outputs:
//   build/release/moonlight-arm.nexe      what the TV runs (Tizen 3.0 is 32-bit ARM)
//   build/release/moonlight-x86_64.nexe   same code for the desktop Chromium 47 test rig
import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const native = path.join(root, 'native');
const toolchain = process.env.MOONLIGHT_TOOLCHAIN || path.resolve(root, '..', 'toolchain');
const sdk = path.join(toolchain, 'sdk', 'pepper_63');
const bin = path.join(sdk, 'toolchain', 'win_pnacl', 'bin');
const python = path.join(toolchain, 'py2', 'tools', 'python.exe');
const diag = process.argv.includes('--diag');
const buildX64 = !process.argv.includes('--no-x64');
const out = path.join(root, 'build', diag ? 'diag' : 'release');

for (const p of [bin, python]) {
  if (!fs.existsSync(p)) {
    console.error(`Missing ${p}\nSee "Rebuilding" in README.md for the toolchain layout.`);
    process.exit(1);
  }
}

// The upstream .mk fragments stay the single source of truth for library file lists.
function readMk(file) {
  const vars = {};
  const text = fs.readFileSync(path.join(native, 'mk', file), 'utf8').replace(/\\\r?\n/g, ' ');
  for (const line of text.split(/\r?\n/)) {
    const m = line.match(/^\s*(\w+)\s*:=\s*(.*)$/);
    if (m) {
      const expand = (s) => s.replace(/\$\((\w+)\)/g, (_, v) => expand(vars[v] ?? ''));
      vars[m[1]] = expand(m[2]).trim();
    }
  }
  return vars;
}
const words = (s) => s.split(/\s+/).filter(Boolean);

const common = readMk('common-c.mk');
const opus = readMk('opus.mk');
const h264 = readMk('h264bitstream.mk');
const gs = readMk('libgamestream.mk');

const appSources = fs.readdirSync(native).filter((f) => /\.(c|cpp)$/.test(f));
const sources = [
  ...words(opus.OPUS_SOURCE),
  ...words(h264.H264BS_SOURCE),
  ...words(common.COMMON_C_SOURCE),
  ...words(gs.LIBGS_C_SOURCE),
  ...appSources,
];

const includes = [
  path.join(sdk, 'include'),
  path.join(sdk, 'include', 'pnacl'),
  ...words(common.COMMON_C_INCLUDE),
  ...words(opus.OPUS_INCLUDE),
  ...words(h264.H264BS_INCLUDE),
  ...words(gs.LIBGS_C_INCLUDE),
  'ports/include',
].map((p) => `-I${p}`);

const baseFlags = ['-O2', '-pthread', '-DNDEBUG', '-Wno-long-long', '-Wall', '-MMD'];
const cFlags = [
  ...words(common.COMMON_C_C_FLAGS),
  ...words(opus.OPUS_C_FLAGS),
  // Vendored C libraries: their warnings are upstream's business, ours are not hidden.
  '-w',
];
const cxxFlags = ['-std=gnu++11', '-Werror', ...(diag ? ['-DMOONLIGHT_DIAG'] : [])];

function run(tool, args) {
  return new Promise((resolve, reject) => {
    const child = spawn(python, ['-OO', path.join(bin, 'pydir', 'loader.py'), tool, ...args], {
      cwd: native,
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    let log = '';
    child.stdout.on('data', (d) => (log += d));
    child.stderr.on('data', (d) => (log += d));
    child.on('error', reject);
    child.on('close', (code) =>
      code === 0 ? resolve(log) : reject(new Error(`${tool} failed (${code})\n${args.slice(0, 3).join(' ')} ...\n${log}`)));
  });
}

const mtime = (f) => (fs.existsSync(f) ? fs.statSync(f).mtimeMs : 0);
const flagStamp = createHash('sha1').update(JSON.stringify([baseFlags, cFlags, cxxFlags, includes])).digest('hex');
const stampFile = path.join(out, 'flags.stamp');
const flagsChanged = !fs.existsSync(stampFile) || fs.readFileSync(stampFile, 'utf8') !== flagStamp;

function isFresh(obj, dep) {
  if (!fs.existsSync(obj) || !fs.existsSync(dep)) return false;
  const deps = fs.readFileSync(dep, 'utf8').replace(/\\\r?\n/g, ' ').replace(/^.*?\.o:\s*/s, '');
  const t = mtime(obj);
  return deps.split(/(?<!\\)\s+/).filter(Boolean).every((d) => {
    const f = path.resolve(native, d.replace(/\\ /g, ' '));
    return fs.existsSync(f) && mtime(f) <= t;
  });
}

const started = Date.now();
if (flagsChanged) fs.rmSync(path.join(out, 'obj'), { recursive: true, force: true });
fs.mkdirSync(out, { recursive: true });
fs.writeFileSync(stampFile, flagStamp);

const objects = [];
const queue = [];
for (const src of sources) {
  const obj = path.join(out, 'obj', src.replace(/\.(c|cpp)$/, '.o'));
  objects.push(obj);
  if (isFresh(obj, obj.replace(/\.o$/, '.d'))) continue;
  fs.mkdirSync(path.dirname(obj), { recursive: true });
  const cxx = src.endsWith('.cpp');
  queue.push({ src, args: [cxx ? 'pnacl-clang++' : 'pnacl-clang',
    ['-c', src, '-o', obj, ...baseFlags, ...(cxx ? cxxFlags : cFlags), ...includes]] });
}

console.log(`Compiling ${queue.length} of ${sources.length} files`);
const errors = [];
// Leave a couple of hardware threads free so the PC stays responsive.
const jobs = Math.max(2, os.cpus().length - 2);
await Promise.all(Array.from({ length: jobs }, async () => {
  for (let job = queue.shift(); job && !errors.length; job = queue.shift()) {
    try {
      const log = await run(...job.args);
      if (log.trim()) console.log(log.trim());
    } catch (e) {
      errors.push(e.message);
    }
  }
}));
if (errors.length) {
  console.error(errors.join('\n\n'));
  process.exit(1);
}

const bc = path.join(out, 'moonlight.bc');
const pexe = path.join(out, 'moonlight.pexe');
if (objects.some((o) => mtime(o) > mtime(bc))) {
  console.log('Linking');
  await run('pnacl-clang++', ['-o', bc, ...objects, '-O2',
    `-L${path.join(sdk, 'lib', 'pnacl', 'Release')}`, `-L${path.join(native, 'ports', 'lib', 'pnacl', 'Release')}`,
    ...['nacl_player', 'ppapi_gles2', 'ppapi', 'ppapi_cpp', 'curl', 'z', 'ssl', 'crypto', 'nacl_io'].map((l) => `-l${l}`),
    '-pthread']);
}

const targets = [['arm', 'moonlight-arm.nexe'], ...(buildX64 ? [['x86-64', 'moonlight-x86_64.nexe']] : [])];
if (mtime(bc) > mtime(pexe)) await run('pnacl-finalize', ['-o', pexe, bc]);
await Promise.all(targets.map(async ([arch, name]) => {
  const file = path.join(out, name);
  if (mtime(pexe) <= mtime(file)) return;
  console.log(`Translating for ${arch}`);
  // The input's path ends up in the module, so don't use the absolute one
  await run('pnacl-translate', ['-arch', arch, '-O2', '-threads=4', path.relative(native, pexe).replaceAll('\\', '/'), '-o', file]);
}));

for (const [, name] of targets) {
  console.log(`${name}: ${(fs.statSync(path.join(out, name)).size / 1048576).toFixed(1)} MB`);
}
console.log(`Done in ${((Date.now() - started) / 1000).toFixed(1)} s`);
