import { useSyncExternalStore } from "react";
import { sha256 } from "@noble/hashes/sha256";
import { bytesToHex } from "@noble/hashes/utils";
import { Zip, ZipPassThrough } from "fflate";
import { inAndroidApp } from "./shell";
import type { Api } from "../personal/api";

export type Rights = { receive: boolean; read: boolean; write: boolean; manage: boolean };
export type Entry = { name: string; size: number; folder: boolean };
export const block = 512 * 1024;
export const join = (base: string, name: string) => (base ? base + "/" + name : name);
export const reason = (e: unknown) => (e instanceof Error ? e.message : String(e));
export function exchange<T>(api: Api, node: string, action: string, body = {}) {
  return api.call<T>("POST", "/exchange", { ...body, node, action });
}
export async function list(api: Api, node: string, path: string) {
  const { entries } = await exchange<{ entries: Entry[] }>(api, node, "list", { path });
  if (
    !Array.isArray(entries) ||
    entries.some(
      (e) =>
        typeof e.name !== "string" ||
        !e.name ||
        e.name.startsWith(".") ||
        /[\\/:\x00-\x1f]/.test(e.name) ||
        !Number.isSafeInteger(e.size) ||
        e.size < 0,
    )
  )
    throw Error("Invalid directory listing");
  return entries.sort((a, b) => Number(b.folder) - Number(a.folder) || a.name.localeCompare(b.name));
}
function encode(bytes: Uint8Array) {
  let raw = "";
  for (let i = 0; i < bytes.length; i += 8192) raw += String.fromCharCode(...bytes.subarray(i, i + 8192));
  return btoa(raw);
}
export function bytes(n: number) {
  const i = Math.min(4, Math.floor(Math.log2(Math.max(n, 1)) / 10));
  return (n / 1024 ** i).toFixed(i ? 1 : 0) + " " + ["B", "KiB", "MiB", "GiB", "TiB"][i];
}
export type Job = {
  id: string;
  node: string;
  path: string;
  direction: "send" | "get";
  size: number;
  done: number;
  state: "queued" | "active" | "paused" | "failed" | "done" | "canceled";
  speed: number;
  time: number;
  error?: string;
};
type Work = {
  api: Api;
  file?: File;
  folder?: boolean;
  hash?: string;
  replace?: boolean;
  parts: Uint8Array<ArrayBuffer>[];
};
const work = new Map<string, Work>();
const listeners = new Set<() => void>();
const historyStorage = ["cranibox", "transfers", "history"].join(".");
let jobs: Job[] = [];
try {
  const saved = JSON.parse(localStorage.getItem(historyStorage) || "[]");
  if (Array.isArray(saved)) jobs = saved.filter((j) => j?.state === "done" && typeof j.path === "string");
} catch {
  /* No persistent web storage. */
}
function publish() {
  jobs = [
    ...jobs.filter((j) => j.state !== "done" && j.state !== "canceled"),
    ...jobs.filter((j) => j.state === "done" || j.state === "canceled").slice(0, 60),
  ];
  listeners.forEach((cb) => cb());
}
function remember() {
  try {
    localStorage.setItem(historyStorage, JSON.stringify(jobs.filter((j) => j.state === "done").slice(0, 50)));
  } catch {
    /* storage quota */
  }
}
export function useJobs() {
  return useSyncExternalStore(subscribe, () => jobs);
}
function subscribe(cb: () => void) {
  listeners.add(cb);
  return () => {
    listeners.delete(cb);
  };
}
export function clearHistory() {
  jobs = jobs.filter((j) => work.has(j.id));
  remember();
  publish();
}
function stopped(job: Job) {
  if (job.state !== "active") throw Error("Stopped");
}
function progress(job: Job) {
  const start = performance.now(),
    offset = job.done;
  return (delta: number) => {
    job.done += delta;
    job.speed = ((job.done - offset) * 1000) / Math.max(performance.now() - start, 1);
    publish();
  };
}
function manifest(job: Job, w: Work) {
  return { path: job.path, size: job.size, sha256: w.hash, replace: w.replace };
}
async function upload(job: Job, w: Work, file: File) {
  if (file.size > 4 * 1024 ** 3) throw Error("File exceeds 4 GiB");
  if (!w.hash) {
    const hash = sha256.create();
    for (let i = 0; i < file.size; i += block) {
      stopped(job);
      hash.update(new Uint8Array(await file.slice(i, i + block).arrayBuffer()));
    }
    w.hash = bytesToHex(hash.digest());
  }
  stopped(job);
  const meta = manifest(job, w);
  const { received } = await exchange<{ received: number }>(w.api, job.node, "begin", meta);
  if (!Number.isSafeInteger(received) || received < 0 || received > file.size) throw Error("Invalid offset");
  job.done = received;
  const advance = progress(job);
  do {
    stopped(job);
    const bytes = new Uint8Array(await file.slice(job.done, job.done + block).arrayBuffer());
    stopped(job);
    const ack = await exchange<{ received: number; done: boolean }>(w.api, job.node, "chunk", {
      ...meta,
      offset: job.done,
      data: encode(bytes),
    });
    if (ack.received !== job.done + bytes.length || ack.done !== (ack.received === file.size))
      throw Error("Invalid transfer acknowledgement");
    advance(bytes.length);
  } while (job.done < file.size);
}
// WebView cannot download blob: URLs itself. The native console hands its
// top-level page a private port and asks the user where to save each file.
let documentPort: MessagePort | undefined;
if (inAndroidApp()) window.addEventListener("message", event => {
  if (event.source || event.data !== "cranibox.documents" || !event.ports[0]) return;
  documentPort = event.ports[0];
});
async function save(data: BlobPart[], name: string) {
  const blob = new Blob(data, { type: "application/octet-stream" });
  if (inAndroidApp()) {
    const port = documentPort;
    if (!port) throw Error("Document picker unavailable");
    const write = (message: string) => new Promise<void>((resolve, reject) => {
      port.onmessage = event => event.data === "ok" ? resolve() : reject(Error(event.data));
      port.postMessage(message);
    });
    await write("save:" + name);
    for (let pos = 0; pos < blob.size; pos += block) {
      const bytes = await blob.slice(pos, pos + block).arrayBuffer();
      await write("data:" + encode(new Uint8Array(bytes)));
    }
    await write("end");
    return;
  }
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = name;
  document.body.append(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 60000);
}
async function download(job: Job, w: Work) {
  const name = job.path.split("/").at(-1)!;
  if (w.folder) job.done = job.size = 0;
  const advance = progress(job);
  async function read(
    path: string,
    size: number,
    parts: Uint8Array<ArrayBuffer>[],
    push?: (b: Uint8Array, final: boolean) => void,
  ) {
    if (size > 4 * 1024 ** 3) throw Error("File exceeds 4 GiB");
    const digest = sha256.create();
    let offset = 0;
    for (const b of parts) {
      digest.update(b);
      offset += b.length;
    }
    do {
      stopped(job);
      const r = await exchange<{ data: string; size: number; sha256: string; eof: boolean }>(w.api, job.node, "read", {
        path,
        offset,
      });
      stopped(job);
      const data = Uint8Array.from(atob(r.data), (c) => c.charCodeAt(0));
      if (
        r.size !== size ||
        data.length !== Math.min(block, size - offset) ||
        r.eof !== (offset + data.length === size)
      )
        throw Error("File changed during download");
      digest.update(data);
      if (r.eof && bytesToHex(digest.digest()) !== r.sha256) {
        parts.length = 0;
        job.done = 0;
        throw Error("SHA-256 mismatch");
      }
      if (push) push(data, r.eof);
      else parts.push(data);
      offset += data.length;
      advance(data.length);
    } while (offset < size);
  }
  if (!w.folder) {
    await read(job.path, job.size, w.parts);
    await save(w.parts, name);
    return;
  }
  const zipData: BlobPart[] = [];
  const zip = new Zip((err, data) => {
    if (err) throw err;
    zipData.push(data.slice());
  });
  const stack = [{ path: job.path, relative: name }];
  let count = 0;
  while (stack.length) {
    stopped(job);
    const dir = stack.pop()!;
    const entries = await list(w.api, job.node, dir.path);
    if (!entries.length) {
      const empty = new ZipPassThrough(dir.relative + "/");
      zip.add(empty);
      empty.push(new Uint8Array(), true);
    }
    for (const item of entries) {
      const path = join(dir.path, item.name),
        relative = join(dir.relative, item.name);
      if (++count > 10000 || path.length > 2048 || job.size + item.size > 2 ** 31)
        throw Error("Folder too large for ZIP");
      if (item.folder) {
        stack.push({ path, relative });
        continue;
      }
      job.size += item.size;
      const entry = new ZipPassThrough(relative);
      zip.add(entry);
      await read(path, item.size, [], (b, final) => entry.push(b, final));
    }
  }
  stopped(job);
  zip.end();
  await save(zipData, name + ".zip");
}
let running: Job | undefined;
async function cleanup(job: Job, w: Work) {
  if (w.file && w.hash) await exchange(w.api, job.node, "cancel", manifest(job, w)).catch(() => {});
  work.delete(job.id);
}
async function pump() {
  if (running) return;
  const job = jobs
    .slice()
    .reverse()
    .find((j) => j.state === "queued");
  if (!job) return;
  running = job;
  job.state = "active";
  job.error = "";
  job.speed = 0;
  publish();
  const w = work.get(job.id)!;
  try {
    if (w.file) await upload(job, w, w.file);
    else await download(job, w);
    job.state = "done";
    work.delete(job.id);
    remember();
  } catch (e) {
    if ((job as Job).state === "canceled") await cleanup(job, w);
    else if ((job as Job).state === "active") {
      job.error = reason(e);
      job.state = "failed";
    }
  } finally {
    running = undefined;
    publish();
    void pump();
  }
}
export function control(job: Job, state: "queued" | "paused" | "canceled") {
  const w = work.get(job.id);
  if (!w) return;
  job.state = state;
  if (state === "canceled" && job !== running) void cleanup(job, w);
  publish();
  void pump();
}
function add(node: string, path: string, size: number, w: Work) {
  const job: Job = {
    id: crypto.getRandomValues(new Uint32Array(4)).join("-"),
    node,
    path,
    size,
    direction: w.file ? "send" : "get",
    done: 0,
    state: "queued",
    speed: 0,
    time: Date.now(),
  };
  work.set(job.id, w);
  jobs.unshift(job);
  publish();
  void pump();
}
export function getFile(api: Api, node: string, path: string, item: Entry) {
  add(node, path, item.size, { api, parts: [], folder: item.folder });
}
export function send(api: Api, node: string, files: File[], base: string, replace = false) {
  for (const file of files)
    add(node, join(base, file.webkitRelativePath || file.name), file.size, { api, file, parts: [], replace });
}
export async function dropped(data: DataTransfer): Promise<File[]> {
  const entries = Array.from(data.items)
    .map((i) => i.webkitGetAsEntry?.())
    .filter((v): v is FileSystemEntry => !!v);
  if (!entries.length) return Array.from(data.files);
  const files: File[] = [];
  async function walk(e: FileSystemEntry) {
    if (e.isFile) {
      const file = await new Promise<File>((ok, bad) => (e as FileSystemFileEntry).file(ok, bad));
      Object.defineProperty(file, "webkitRelativePath", { value: e.fullPath.slice(1), configurable: true });
      files.push(file);
    } else if (e.isDirectory) {
      const reader = (e as FileSystemDirectoryEntry).createReader();
      for (;;) {
        const batch = await new Promise<FileSystemEntry[]>((ok, bad) => reader.readEntries(ok, bad));
        if (!batch.length) break;
        for (const item of batch) await walk(item);
      }
    }
  }
  for (const entry of entries) await walk(entry);
  return files;
}
