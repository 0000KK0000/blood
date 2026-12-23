// Host for Blood's opt-in threaded wasm target (`wasm32-threads`).
// Creates one shared WebAssembly.Memory, spawns a Node Worker for each wasm thread-spawn
// import call, and gives each Worker instance its own stack pointer + TLS block.
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { Worker, isMainThread, parentPort, workerData } from "node:worker_threads";

const WASM = new URL("./wt.wasm", import.meta.url);
const MAX_PAGES = 4096; // 256 MiB, must be <= the linker's --max-memory
const INITIAL_PAGES = 1024; // 64 MiB
const THREADS = Number(process.env.WT_THREADS ?? process.argv[2] ?? 4);

const makeImports = (memory, spawn) => ({
  env: {
    memory,
    blood_wasm_worker_count: () => THREADS,
    blood_wasm_monotonic_ns: () => process.hrtime.bigint(),
    blood_wasm_thread_spawn: spawn,
  },
});

if (isMainThread) {
  const bytes = readFileSync(WASM);
  const module = new WebAssembly.Module(bytes);
  const memory = new WebAssembly.Memory({
    initial: INITIAL_PAGES,
    maximum: MAX_PAGES,
    shared: true,
  });
  const workers = [];
  let spawned = 0;
  const spawn = (slot, stackTop, tlsPtr) => {
    console.log(`[host] spawn slot=${slot} sp=0x${(stackTop >>> 0).toString(16)} tls=0x${(tlsPtr >>> 0).toString(16)}`);
    const worker = new Worker(fileURLToPath(import.meta.url), {
      workerData: { module, memory, slot, stackTop, tlsPtr, threads: THREADS },
    });
    worker.on("error", (err) => {
      console.error(`[worker ${slot}] error:`, err);
      process.exitCode = 1;
    });
    worker.on("message", (msg) => console.log(`[worker ${slot}] ${msg}`));
    workers.push(worker);
    spawned += 1;
    return 0;
  };

  const { exports: ex } = new WebAssembly.Instance(module, makeImports(memory, spawn));
  if (ex.__wasm_call_ctors) ex.__wasm_call_ctors();

  const t0 = performance.now();
  const width = ex.wt_width();
  console.log(`width: ${width}`);
  const parSum = ex.wt_par_sum();
  console.log(`par_map sum: ${parSum} (expected 20)`);
  const workersSum = ex.wt_run_workers();
  console.log(`run_workers sum: ${workersSum} (expected 30)`);
  const scaleSum = ex.wt_scale();
  console.log(`scale sum over 8 tasks: ${scaleSum} (expected 204)`);
  const atomic = ex.wt_atomic_count(20000);
  console.log(`atomic count: ${atomic} (expected 80000)`);
  const mutex = ex.wt_mutex_count(20000);
  console.log(`mutex count: ${mutex} (expected 80000)`);
  const ms = (performance.now() - t0).toFixed(1);
  console.log(`elapsed ${ms} ms, spawned ${spawned} worker(s), threads=${THREADS}`);

  let failures = 0;
  if (parSum !== 20n) { console.error("FAIL par_map"); failures += 1; }
  if (workersSum !== 30n) { console.error("FAIL run_workers"); failures += 1; }
  if (scaleSum !== 204n) { console.error("FAIL scale"); failures += 1; }
  if (atomic !== 80000n) { console.error("FAIL atomic count"); failures += 1; }
  if (mutex !== 80000n) { console.error("FAIL mutex count"); failures += 1; }
  if (THREADS > 1 && width < 2n) { console.error("FAIL width < 2 (did not spawn workers?)"); failures += 1; }
  process.exitCode = failures === 0 ? 0 : 1;

  // Pool carriers park forever (like native threads in a process); terminate the Worker hosts.
  await Promise.all(workers.map((w) => w.terminate()));
} else {
  const { module, memory, slot, stackTop, tlsPtr, threads } = workerData;
  try {
    const { exports: ex } = new WebAssembly.Instance(
      module,
      makeImports(memory, () => -1),
    );
    ex.__stack_pointer.value = stackTop;
    ex.__wasm_init_tls(tlsPtr);
    // `pool_thread_entry(slot: u64) -> u64` exports as an i64 wasm function, so JS passes BigInt.
    ex.blood_wasm_worker_entry(BigInt(slot));
    parentPort.postMessage("exited");
  } catch (err) {
    parentPort.postMessage(`threw: ${err?.stack ?? err}`);
    process.exitCode = 1;
  }
}
