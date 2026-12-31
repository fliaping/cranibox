#!/usr/bin/env node
// Offline release signing. Only the build host has a private key.
import { createHash, createPrivateKey, createPublicKey, generateKeyPairSync, sign } from 'node:crypto';
import { chmodSync, copyFileSync, existsSync, mkdirSync, mkdtempSync, readFileSync, renameSync, rmSync, statSync, writeFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { join, resolve } from 'node:path';
import { execFileSync } from 'node:child_process';
const [command, platform, version, runtime, desktop, destination] = process.argv.slice(2);
const dir = join(homedir(), '.config', 'cranibox-release');
const path = process.env.CRANIBOX_RELEASE_KEY_FILE || join(dir, 'release.pem');
if (command === 'init') {
  if (!process.env.CRANIBOX_RELEASE_KEY_FILE) mkdirSync(dir, { recursive: true, mode: 0o700 });
  if (!existsSync(path)) {
    const pair = generateKeyPairSync('ed25519');
    writeFileSync(path, pair.privateKey.export({format:'pem',type:'pkcs8'}), {mode:0o600,flag:'wx'});
  }
}
if (!existsSync(path)) throw Error('Run direct.mjs init once on the signing host.');
if (process.platform !== 'win32' && (statSync(path).mode & 0o077)) throw Error('Protect release.pem with mode 0600.');
const key = createPrivateKey(readFileSync(path));
if (key.asymmetricKeyType !== 'ed25519') throw Error('Ed25519 signing key required');
const pub = Buffer.from(createPublicKey(key).export({format:'jwk'}).x,'base64url').toString('base64');
if (command === 'init' || command === 'public') { console.log(pub); process.exit(0); }
const apps = new Map([['win32-x64','cranibox-setup.exe'],['darwin-arm64','Cranibox.app'],['linux-x64-gnu','Cranibox.AppImage'],['android-arm64','cranibox-android.apk']]);
apps.set('darwin-x64', apps.get('darwin-arm64'));
apps.set('linux-arm64-gnu', null);
if (command !== 'pack' || !apps.has(platform) || !/^\d+\.\d+\.\d+(-[a-zA-Z0-9.-]+)?$/.test(version) || !destination)
  throw Error('Usage: direct.mjs pack <platform> <version> <runtime or - for android> <desktop or -> <exports directory>');
if (desktop !== '-' && !apps.get(platform)) throw Error('This platform only supports runtime updates.');
if (platform === 'android-arm64' && desktop === '-') throw Error('android-arm64 requires an APK path.');
const keys = JSON.parse(readFileSync(new URL('../../crates/workspace-node/src/update/release-keys.json', import.meta.url)));
if (!keys.peer.includes(pub)) throw Error('Untrusted peer signing key. Publish its public key before using it.');
const root = resolve(destination,platform);
mkdirSync(root,{recursive:true,mode:0o700});
const stage = mkdtempSync(join(root,'.stage-'));
function archive(name,input,member) {
  const out = join(stage,name+'.tgz');
  execFileSync('python3',['-c',[
    'import tarfile,sys,os,pathlib',
    'src=pathlib.Path(sys.argv[1])',
    'assert src.is_file() or (src.is_dir() and src.name.endswith(".app"))',
    'def safe(m):',
    ' if not (m.isdir() or m.isfile()): raise ValueError("non-regular entry: "+m.name)',
    ' m.uid=m.gid=0; m.uname=m.gname=""; m.mtime=0; return m',
    'with tarfile.open(sys.argv[2],"w:gz",format=tarfile.USTAR_FORMAT,compresslevel=5) as tar:',
    ' tar.add(src,arcname="package/"+sys.argv[3],filter=safe)',
  ].join('\n'),resolve(input),out,member]);
  const size = statSync(out).size;
  if (size <= 0 || size > 512*1024*1024) throw Error('Invalid package size');
  return { size, sha512:createHash('sha512').update(readFileSync(out)).digest('base64') };
}
try {
  let runtimeInput = runtime;
  if (platform === 'android-arm64' && runtime === '-') {
    runtimeInput = join(stage, '.android-apk-marker');
    writeFileSync(runtimeInput, `cranibox-android-apk ${version}\n`);
  }
  if ((platform === 'darwin-arm64' || platform === 'darwin-x64') && process.platform === 'darwin') {
    // Reject bundle-bound executables (e.g. Cranibox.app/Contents/MacOS/cranibox) whose
    // code signature seals Info.plist and fails standalone `codesign --verify --strict`.
    const probe = join(stage, '.verify-runtime');
    copyFileSync(runtimeInput, probe);
    try {
      execFileSync('/usr/bin/codesign', ['--verify', '--strict', probe], { stdio: 'pipe' });
    } catch (err) {
      const detail = err?.stderr ? String(err.stderr).trim() : String(err);
      throw Error(`Standalone macOS runtime failed codesign --verify --strict (do not pass a binary from inside Cranibox.app): ${detail}`);
    } finally {
      rmSync(probe, { force: true });
    }
  }
  const manifest = JSON.stringify({format:'cranibox-release-v1',platform,version,
    runtime: archive('runtime',runtimeInput,platform === 'win32-x64' ? 'bin/cranibox.exe':'bin/cranibox'),
    desktop: desktop === '-' ? null : archive('desktop',desktop,'app/'+apps.get(platform)) });
  if (platform === 'android-arm64' && runtime === '-') rmSync(runtimeInput, { force: true });
  const signature = sign(null,Buffer.from(manifest),key).toString('base64');
  writeFileSync(join(stage,'release.json'),JSON.stringify({manifest,signature}),{mode:0o600});
  chmodSync(stage,0o700);
  renameSync(stage,join(root,version));
  console.log('Signed',platform,version);
} finally { if (existsSync(stage)) rmSync(stage,{recursive:true}); }
