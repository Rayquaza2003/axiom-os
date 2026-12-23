# Axiom

**An AI-native operating system layer.** AI is a system resource with one scheduler. Your files form a graph instead of a folder tree. Apps hold only the capabilities you grant. Nothing leaves the device without your consent. All your devices work as one computer.

This repository holds two things:

- **The blueprint** ([`specs/`](specs/)): the architecture of a complete operating system in seven planes, from a capability microkernel up to the app runtime. Every spec is tagged by feasibility, from "buildable today" to "research".
- **A working prototype** ([`src/`](src/)): a C++20 program that runs today as a layer on top of macOS. It implements the data plane, the AI core, the device mesh, the app runtime, a system AI daemon (`axion`) and an AI activity monitor.

> **Status:** personal prototype, v0.1. macOS on Apple Silicon is the tested platform. Most of it also runs on Linux, but parts of the Linux path are untested. Windows is not supported yet.

## Contents

- [The idea](#the-idea)
- [Architecture](#architecture)
- [Getting started](#getting-started)
- [Command reference](#command-reference)
- [axion: AI as a system service](#axion-ai-as-a-system-service)
- [AI activity monitor](#ai-activity-monitor)
- [Measuring: axiom bench](#measuring-axiom-bench)
- [Device mesh](#device-mesh)
- [Apps](#apps)
- [Egress firewall](#egress-firewall)
- [Configuration](#configuration)
- [Data layout](#data-layout)
- [Security model](#security-model)
- [Design rules](#design-rules)
- [Testing](#testing)
- [Status and roadmap](#status-and-roadmap)
- [Repository layout](#repository-layout)

## The idea

Today's operating systems were designed before AI. Every AI app brings its own model and loads its own copy into memory. They all compete for the same GPU, and each one can read whatever the user can read. Files sit in folders that record where they are, not what they are. Each device is an island.

Axiom rethinks six things:

| Principle | What it means |
|---|---|
| **AI is a system resource** | A Neural Resource Manager (NRM) owns accelerator time and model memory, the way a CPU scheduler owns cores. There is one queue with priority tiers and preemption, and one loaded copy of each model. |
| **Data is a graph** | Content-addressed objects carry tags, projects, names and provenance as graph edges. You find things by what they are and how they relate, with semantic search over everything. |
| **Capabilities, not ambient authority** | An app gets only what you grant: search, a tag scope, model access, one network host. Grants are checked on every call, and revoking one takes effect immediately. |
| **Nothing leaves without consent** | Every outbound call passes an egress firewall. It denies by default and keeps a per-destination allowlist. Model context needs per-request approval and has a byte budget. The audit log survives a rollback. |
| **All devices are one computer** | An encrypted mesh syncs data and roams session state between your devices, and one device can run inference for another. |
| **Intent first** | A workspace is a saved query over the graph ("Q3 planning"), not a folder or a set of app windows. |

The blueprint's key observation: P0 (the capability kernel) and P3 (the AI core) are the only planes that change what an OS *is*. The rest follow from them.

## Architecture

### The seven planes (target system)

```
 P6  Runtime    apps in capability-bounded containers, SDK, signed bundles
 P5  Session    intent workspaces, info layers, unified input, compositor
 P4  Mesh       trusted device mesh: sync, state roaming, resource brokerage
 P3  AI core    Neural Resource Manager, model registry, semantic index, egress firewall
 P2  Data       content-addressed object store, relationship graph, snapshots
 P1  Servers    user-space drivers, filesystem, network stack (crash-isolated)
 P0  Kernel     microkernel: capabilities, IPC, scheduling, verified boot
```

P0 is the only trusted code. Everything above it runs as unprivileged, crash-isolated servers that hold authority only through unforgeable capabilities. Each spec carries one of four feasibility tags:
- 🟢 buildable
- 🟡 hard but known
- 🔴 research
- ⏳ decades

The plan for the kernel (decision P0.1): Linux first, later seL4 with Linux in a VM for drivers. The first bare-metal target is the RK3588. Phase-gated milestones are in [`specs/build/sequence.md`](specs/build/sequence.md).

### What the prototype implements

The prototype has no kernel of its own. It runs on a host OS, and the `platform` module stands in for P0 and P1: it is the only code that touches the host. Moving Axiom to another kernel means rewriting that one module.

```
  axiom CLI / TUI          sandboxed apps              other AI tools
         │               (native or wasm)           (OpenAI-compatible)
         │                      │ JSON calls,                │
         │                      │ checked per grant          │ HTTP + API key
         ▼                      ▼                            │
  ┌───────────────────────────────────────────────┐          │
  │ shell:   Axiom facade, app broker, monitor    │          │
  │ core-ai: planner, summarizer, egress firewall │          │
  └─────────┬─────────────────────────┬───────────┘          │
            │ objects, graph,         │ embed / generate     │
            │ vectors                 │ with priority tier   │
            ▼                         ▼ (unix socket)        ▼
  ┌──────────────────┐   ┌────────────────────────────────────────────┐
  │ core-data        │   │ axion: one NRM queue, one model backend    │
  │ (one SQLite db)  │   └─────────────────────┬──────────────────────┘
  └─────────┬────────┘                         ▼
            │ mesh: Noise-encrypted     built-in llama.cpp engine, an
            ▼ sync, roaming, jobs       OpenAI-compatible server (Ollama),
      your other devices                or a paired device (AXIOM_OFFLOAD)
```

When `axion` is not running, each Axiom process runs its own NRM in-process with the same backend.

| Module | Plane | Responsibility |
|---|---|---|
| [`platform`](src/platform) | P0/P1 stand-in | All host access: files, clock, HTTP client and server, TCP and unix sockets, randomness, sandboxed processes, launchd services, clipboard, text-to-speech, per-process accounting |
| [`data`](src/data) | P2 | Blake3 + FastCDC content-addressed objects, graph edges (tags, names, projects, provenance), passage vectors, FTS5 keyword index, replicated deletions (tombstones), copy-on-write snapshots; all in one SQLite file |
| [`ai`](src/ai) | P3 | `NpuBackend` interface and `LocalBackend`; the NRM (priority tiers, aging, chunk-level preemption); planner; summarizer; egress firewall |
| [`mesh`](src/mesh) | P4 | Noise NNpsk0 pairing, two-device sync, relay, address failover, resource broker, `RemoteBackend` for offloading inference |
| [`shell`](src/shell) | P5/P6 | The `Axiom` facade, the `axiom` CLI and TUI, the app broker (OS sandbox, wasm runtime, signing), `axion` and the AI activity monitor |
| [`engine`](src/engine) | P3 | llama.cpp in-process (Metal): an `NpuBackend` that batches generations, keeps paused ones in memory, and loads models on demand |
| [`sdk`](sdk) | P6 | `axiom_app.hpp`, a header-only C++ SDK for app authors, native and wasm32 |

### How the pieces work

**Import and ask.** `axiom import DIR` takes each text file and:
- stores it as a content-addressed object;
- records its file name;
- tags it with its folder name;
- links it to a project, if one is given;
- embeds its passages at background priority.

`axiom ask` then answers in four steps:
1. **Plan.** The planner pulls dates ("Q3", "last week", "yesterday"), known tags and search terms out of the question. When an LLM is configured, it refines the terms and tags.
2. **Search.** Below 0.7 confidence, the query falls back to keyword search. Otherwise it runs hybrid search: cosine similarity over passage vectors, filtered by tags, project and time span, with matching tags boosted.
3. **Summarize.** Summaries come from the LLM, or are extractive when none is configured.
4. **Save (optional).** Writes always need an explicit flag. `--save` stores the answer as a new object linked `derived_from` its sources.

**Scheduling.** The NRM has three tiers: realtime, interactive and background.
- **Aging:** a waiting job gains one tier every 30 seconds, so background work never starves.
- **Preemption:**
  - Embeddings run in 16-text chunks, so a higher-priority job waits for at most one chunk.
  - Generations stream in 8-token slices. Between slices, a waiting higher-tier job goes first, and the generation then resumes exactly where it stopped. On Ollama, slicing an uninterrupted answer costs nothing measurable: a 308-token answer took 0.88× as long in 16-token slices and came out identical.
- **One queue:** with `axion` running, every process's jobs share the daemon's queue.

**Session roaming.** Workspaces, the active workspace and the clipboard are stored as graph edges, so they travel with every mesh sync. `axiom ws open` with no name reopens whatever workspace was last active, possibly on another device.

## Getting started

### Quick start on a MacBook Air (M5 or any Apple Silicon Mac)

No compiler needed. The commands go in the **Terminal** app.

1. **Check macOS.** Open Apple menu → About This Mac. The download needs macOS 27 or later. If yours is older, update in System Settings → General → Software Update, or [build from source](#build-and-test).
2. **Get the AI models** (recommended, about 2.2 GB). Install [Ollama](https://ollama.com/download), open it once, then run:

   ```sh
   ollama pull qwen2.5:3b-instruct
   ollama pull nomic-embed-text
   ```

   Do this before step 5: a store made without the embedding model cannot switch to it later. If you skip the models, Axiom still works, with keyword-style search and simple extracted summaries.
3. **Install Axiom.** Download [Axiom-0.1.1.dmg](https://github.com/Rayquaza2003/axiom-os/releases/download/v0.1.1/Axiom-0.1.1.dmg), open it, and drag `Axiom.app` to Applications. Open Axiom. macOS blocks it the first time because it is not notarized: go to **System Settings → Privacy & Security**, click **Open Anyway**, and open it again. A dialog confirms the setup and shows which models it found.
4. **Make the `axiom` command available**, then check that the service runs:

   ```sh
   echo 'export PATH="$HOME/.local/bin:$PATH"' >> ~/.zshrc
   source ~/.zshrc
   axiom daemon status
   ```
5. **Use it** on a folder of text files (replace `~/Documents/notes` with your own):

   ```sh
   axiom import ~/Documents/notes
   axiom ask "what did we decide about pricing"   # lists the matching files
   axiom ask "summarize pricing"                  # writes a summary from them
   axiom tui                                      # terminal UI, Esc quits
   ```

If the dialog in step 3 shows no chat model or `offline` embeddings, finish step 2 and open Axiom again. If you had already imported files without the models, move the old store away first (`mv ~/.axiom ~/.axiom-old`), open Axiom again, and import again.

### Requirements

- **macOS on Apple Silicon** is the tested platform. Linux runs the core, but its app sandbox (bubblewrap) is untested. `axiom daemon install` and `axiom monitor` are macOS-only.
- **A C++20 compiler and CMake 3.24+.** Development uses Apple clang 21 and CMake 3.30. `brew install cmake libsodium`. The first configure downloads the other dependencies (llama.cpp, wasmtime, nlohmann/json, CLI11, FTXUI, BLAKE3, QR-Code-generator); SQLite and libcurl come with macOS.
- **Optional: Ollama**, or any OpenAI-compatible server, for real models. Without one, Axiom runs fully offline with lexical embeddings and extractive summaries.

### Install from the .dmg (macOS)

**Download:** [Axiom-0.1.1.dmg](https://github.com/Rayquaza2003/axiom-os/releases/download/v0.1.1/Axiom-0.1.1.dmg) from the [v0.1.1 release](https://github.com/Rayquaza2003/axiom-os/releases/tag/v0.1.1).

The release build needs an **Apple Silicon Mac** (arm64) running **macOS 27 or later**. On an older macOS, build from source (below).

1. Open the `.dmg` and drag `Axiom.app` to Applications.
2. The release build is ad-hoc signed, not notarized, so macOS blocks its first launch. Allow it in one of two ways:
   - open Axiom once, then go to **System Settings → Privacy & Security** and click **Open Anyway**; or
   - run `xattr -dr com.apple.quarantine /Applications/Axiom.app`.

   SHA-256 of `Axiom-0.1.1.dmg`: `510652f796cd8a2079b3d03ee29d75621a021f9545eff919bcd5e818e5068050`
3. Open it once. Opening it:
   - registers `axion` to start at login, running from inside the app;
   - links the `axiom` command to `~/.local/bin/axiom`;
   - uses `qwen2.5:3b-instruct` and `nomic-embed-text` if Ollama has already downloaded them. Set `AXIOM_ENGINE_MODEL` / `AXIOM_ENGINE_EMBED` before opening to choose others.
4. A dialog confirms what was set up. Opening it again redoes setup.

To remove it, run `axiom daemon uninstall`, then delete the app and `~/.local/bin/axiom`.

To build the `.dmg` yourself:

```sh
./packaging/macos/build-dmg.sh     # writes dist/Axiom-<version>.dmg
```

The `.dmg` is ad-hoc signed, which is enough on the Mac that built it. Other Macs refuse an app that is not notarized. To ship it, set `AXIOM_SIGN_ID` (a "Developer ID Application" identity, from the Apple Developer Program) and `AXIOM_NOTARY_PROFILE` (a `xcrun notarytool store-credentials` profile). The same script then signs with the hardened runtime, notarizes and staples.

### Build and test

```sh
cmake -S . -B build                         # first run downloads dependencies
cmake --build build -j                      # builds build/bin/axiom and build/bin/axion
ctest --test-dir build --output-on-failure  # gate tests
```

Put `build/bin` on your `PATH`. Data lives in `~/.axiom` unless `AXIOM_HOME` says otherwise.

### First run

```sh
axiom import ~/notes --project q3      # index a folder of text files
axiom ask "summarize Q3 docs"
axiom ask "what did we decide about pricing" --save
axiom ws save planning "q3 finance"    # a workspace is a saved query
axiom brief                            # daily briefing
axiom tui                              # terminal UI (Esc quits, Ctrl-S speaks)
```

### Use real models

```sh
ollama pull qwen2.5:3b-instruct
ollama pull nomic-embed-text
export AXIOM_LLM_MODEL=qwen2.5:3b-instruct   # LLM summaries and query planning
export AXIOM_EMBED_MODEL=nomic-embed-text    # semantic vectors
```

A store is tied to one embedding dimension. To change the embedding model, use a fresh `AXIOM_HOME` and import again.

### Or run the models inside Axiom

The built-in engine runs llama.cpp (Metal) in-process, so no model server is needed. It takes a GGUF path, or `ollama:NAME[:TAG]` to reuse a model Ollama has already downloaded:

```sh
export AXIOM_ENGINE_MODEL=ollama:qwen2.5:3b-instruct   # or /path/to/model.gguf
export AXIOM_ENGINE_EMBED=ollama:nomic-embed-text
axion
```

- **Batching:** up to 4 generations run side by side, and each step decodes one token for all of them in a single batch. Embeddings are batched too: up to 16 texts per decode. A new request joins the batch at once, so a question never waits for another answer to finish. When all slots are busy, higher tiers start first.
- **Fits the machine:** before loading a chat model, the engine reads its size, layer count and context memory from the GGUF header, then checks what the machine can give right now: free memory (halved under memory pressure) and the GPU's working set. It picks a plan and shows it in `axiom daemon status`:
  - Enough room: all layers on the GPU, full context.
  - Too little: only as many layers as fit go on the GPU. The rest run on the CPU from the memory-mapped model file, which the OS reads, and drops again, as needed.
  - KV cache too big for the room: the context shrinks.

  With the same 3B model, a 1 GB budget ran 8 of 36 layers on the GPU, while a normal day on this Mac ran all 36. `AXIOM_ENGINE_MEMORY` caps the budget, in MB.
- **Memory over time:** each model loads when a request first needs it, so embedding never loads the chat model. The engine then unloads in two stages:
  - After `AXIOM_ENGINE_IDLE` seconds idle (default 120), its contexts are freed but the model stays mapped. The next answer costs 0.1 s more.
  - After `AXIOM_ENGINE_UNLOAD` seconds (default 900), or as soon as macOS reports memory pressure, the model goes too. Its file stays in the OS cache, so reloading costs about 0.7 s more. An idle `axion` uses about 8 MB and no GPU.
- **Startup:** the first start compiles Metal shaders (about 10 s); later starts take about 2.5 s.
- **Building without it:** `cmake -S . -B build -DAXIOM_ENGINE=OFF`.

### Use another model

Ollama is only one way to run models. Qwen, Nemotron, Llama, Gemma and others work too, if they fit in memory: on a MacBook Air, start with 3B to 8B models at 4-bit. Pick one of these:

```sh
# another model downloaded by Ollama
ollama pull nemotron-mini
AXIOM_ENGINE_MODEL=ollama:nemotron-mini AXIOM_ENGINE_EMBED=ollama:nomic-embed-text axiom daemon install

# GGUF files, without Ollama
AXIOM_ENGINE_MODEL=/path/to/chat-model.gguf AXIOM_ENGINE_EMBED=/path/to/embed-model.gguf axiom daemon install

# another local OpenAI-compatible server, such as LM Studio or llama-server (use its port)
AXIOM_LLM_URL=http://localhost:1234 AXIOM_LLM_MODEL=<chat-model> \
AXIOM_EMBED_URL=http://localhost:1234 AXIOM_EMBED_MODEL=<embed-model> axiom daemon install
```

- The first two use the built-in engine, which does not support every model's chat template. If a model fails there, run it in a server and use the third.
- Axiom sends no API key to a model server, so cloud APIs that need one do not work.
- You can change the chat model at any time. Changing the embedding model usually needs a fresh store and a new import.
- Opening `Axiom.app` again reruns setup and can replace these settings. Rerun your command afterwards.

### Edit code with a local model

`tools/localcode.py` is a small coding harness for [Ollama](https://ollama.com) models. It needs only Python 3.9 or later. Start Ollama in another terminal, with settings that save memory:

```sh
OLLAMA_FLASH_ATTENTION=1 OLLAMA_KV_CACHE_TYPE=q8_0 OLLAMA_NUM_PARALLEL=1 OLLAMA_MAX_LOADED_MODELS=1 ollama serve
```

Then:

```sh
ollama pull qwen3:4b-instruct                      # the best of the models measured below (about 2.5 GB)
tools/localcode.py                                 # agent: it finds the code itself
> The percentile function should return -1.0 when v is empty

tools/localcode.py src/shell/daemon.cpp:23-40      # or show it one file, or a line range of a big one
> In percentile, return -1.0 when v is empty
> /ask what does percentile do?
> /model                                           # list the installed models; /model 2 switches
> /run cmake --build build -j                      # a failure's output goes with your next message
> /undo
```

Without files it works as an agent: the model searches, reads, edits, creates files and runs commands in steps, up to 15 for one request. Name the function or class you mean: the harness looks it up first, so the model does not have to guess. With files (as arguments or with `/add`), the model sees and changes only those, which is more reliable for small models; `/drop` returns to the agent.

Edits stay inside the project. Each one is shown as a diff and written only after you type `y`. The agent's shell commands also wait for your `y`, but once allowed they can do anything you can, so read them. Read that diff: small models sometimes drop or invent code. An edit that breaks Python or JSON syntax, or the brackets of a C-like language, goes back to the model once; if it is still broken, the diff carries a WARNING. Nothing is committed. Switching unloads the previous model, so two never fill the memory together. `/help` lists every command.

It works on any project, not only this one: it edits the git repository you are in, or the current folder when there is none. To run it from anywhere, link it once (`~/.local/bin` must be on your `PATH`):

```sh
mkdir -p ~/.local/bin && ln -sf "$PWD/tools/localcode.py" ~/.local/bin/localcode
cd ~/some/other/project
localcode src/main.py
```

Measured on an 8 GB M1 with those settings: seven small tasks (four edits, one new function, two questions), at most 60 s each, one run and the default context unless noted:

| Model | Passed | Total time | Memory |
|---|---|---|---|
| `qwen3:4b-instruct` | 7 of 7 | 130 s | 3.2 GB |
| `qwen2.5-coder:3b` (two runs) | 6 of 7 | 103 s and 126 s | 2.3 GB |
| `qwen2.5:3b-instruct` | 6 of 7 | 174 s | 2.3 GB |
| `deepseek-coder:6.7b` (`--ctx 4096`) | 3 of 7 | 238 s | 5.2 GB, 12% on the CPU |
| `deepseek-coder:6.7b` (`--ctx 4096`, `q4_0` cache, 120 s a task) | 2 of 7 | 263 s | 4.5 GB |
| `qwen3:4b` (always thinks) | 1 of 7 | 359 s | 3.2 GB |

A model without tool support, such as DeepSeek-Coder, still runs: the harness describes the tools to it in words. It answers questions better than it edits.

Models of 3B to 4B manage small, precise edits in one short range; do not expect changes across several files from them.

## Command reference

| Command | What it does |
|---|---|
| `axiom import DIR [--project P]` | Index a folder of text files |
| `axiom ask QUERY [--cloud URL] [--save] [--speak]` | Answer a question from your data. `--cloud` sends context through the egress firewall, `--save` stores the answer, `--speak` reads it aloud |
| `axiom tag OBJ TAG` / `axiom untag OBJ TAG` | Tag or untag an object (a path or an id prefix). Removals sync as tombstones |
| `axiom ws save NAME QUERY` / `ws open [NAME]` / `ws list` | Workspaces as saved queries. `open` without a name reopens the active one |
| `axiom clip push` / `pull` / `show` | Universal clipboard across paired devices |
| `axiom brief [--speak]` | Daily briefing: new objects, top tags, each workspace's top hits |
| `axiom snapshot [LABEL]` / `axiom rollback [FILE]` | Snapshot the store, or roll back (default: latest snapshot) |
| `axiom egress log` / `allow DEST` / `budget BYTES` | Inspect and configure the egress firewall |
| `axiom tui` | Terminal UI |
| `axiom mesh key` / `join HEX` / `serve ADDR [--jobs]` / `sync ADDR[,ADDR]` / `relay ADDR` | Device mesh |
| `axiom app install DIR` / `run NAME [ARGS]` / `list` / `revoke NAME [CAP]` / `sign DIR` / `trust KEY` | Sandboxed apps |
| `axiom daemon status` / `install` / `uninstall` / `key NAME` / `revoke NAME` | The system AI service |
| `axiom monitor [SECS] [--all] [--watch]` | AI activity monitor |
| `axiom bench [embed or generate] [--secs N]` | Measure interactive latency under background AI load, straight to the model server versus through `axion` |
| `axion` | Run the system AI service in the foreground |

## axion: AI as a system service

`axion` holds the model and the single NRM queue for your user account. Every `axiom` process sends its AI work to it over `$AXIOM_HOME/axion.sock`, along with each job's priority tier. A question asked in one process therefore runs ahead of a background import running in another, and the model is loaded once. When the daemon is not running, processes fall back to in-process inference.

```sh
axion                    # run in the foreground
axiom daemon install      # macOS LaunchAgent: starts at login, restarts if it exits
axiom daemon status
axiom daemon uninstall
```

```
axion up 3s, embedding dim 768, LLM on, API http://127.0.0.1:7779/v1
queued now: realtime 0, interactive 0, background 0
recent jobs        jobs   wait p50   wait p95   run total
  realtime             0
  interactive          5       0 ms       0 ms      2.89 s
  background           1       0 ms       0 ms       22 ms
clients: editor 2 requests in 944 ms, local 4 requests in 1.97 s
```

The job table covers the last 1024 jobs: how long each waited in the queue and how long it ran, per priority tier. The client line totals the requests and time spent on each tool.

`install` copies your shell's `AXIOM_*` variables into the LaunchAgent, because launchd passes no shell environment. While the daemon runs, its model settings apply to every Axiom process.

### Connect other AI tools

Other programs reach the daemon through an OpenAI-compatible API. Each tool gets its own key:

```sh
axiom daemon key editor        # prints the key once; only its hash is stored
axiom daemon key trader --tier background   # a bot or bulk job: your own AI work goes ahead of it
axiom daemon revoke editor     # cuts the tool off on its next request
```

```python
from openai import OpenAI

client = OpenAI(base_url="http://127.0.0.1:7779/v1", api_key="ax-...")
reply = client.chat.completions.create(model="axiom", messages=[{"role": "user", "content": "Hi"}])
print(reply.choices[0].message.content)
```

| Endpoint | Notes |
|---|---|
| `GET /v1/models` | Lists one model, `axiom` |
| `POST /v1/chat/completions` | `stream: true` streams tokens as they are generated; a client that disconnects cancels its generation. A request with `tools` (or `tool` messages) goes to the model server whole and returns its `tool_calls`; it needs `AXIOM_LLM_URL` (Ollama, llama-server), not the built-in engine, and `stream: false` |
| `POST /v1/embeddings` | `input` is a string or a list of strings |

A prompt the model server cut to fit its context fails instead of being answered from the part it kept; for long agent prompts start Ollama with `OLLAMA_CONTEXT_LENGTH=32768` (more context needs more memory). Tool-calling requests are sliced like other chats; a slice that ends inside a tool call runs that call to its end (a few seconds). A background job reads a long prompt in steps of about 2 seconds, so an interactive request does not wait for the whole prompt to be read.

Requests without a valid key get `401`. A key reaches inference only, never your data. The daemon adds about 45 µs per request (100 µs in the slowest 5%) and uses about 6 MB of memory without a model.

**What it can and cannot capture.** A tool uses the daemon only if it is pointed at the daemon. Cloud AI apps (Claude, ChatGPT) run on remote servers. Apps with a built-in engine (LM Studio's chat, Draw Things) send work straight to the GPU. macOS lets no outside program take over another app's GPU work, so neither kind can be routed through `axion` today. The roadmap below covers how to reach further.

## AI activity monitor

`axiom monitor` shows which processes run local AI and what they use. It needs no admin rights.

```
   PID  PROCESS               GPU    CPU  CPU W   MEMORY  NEURAL  MODEL
 79487  llama-server        86.4%  75.8%   1.19   2.3 GB       -  Qwen2.5 3B Instruct (GGUF 1.8 GB)
 15544  Google Chrome        0.0%   0.3%   0.00   221 MB       -  model.tflite (TFLite 4 MB)
   738  Siri AI              0.0%   0.0%   0.00   197 MB       -  spotlight_l2 (Core ML)
AI: GPU 86.4%, CPU 76.1%, 1.19 W CPU, memory 2.7 GB. GPU busy, all processes: 94.2%. Window 3.0s.
```

```sh
axiom monitor              # one report over 2 seconds
axiom monitor 30           # average over a 30-second workload (an efficiency baseline)
axiom monitor --watch      # keep refreshing
axiom monitor --all        # also list every other process that used the GPU
```

A process counts as AI when it holds Neural Engine memory or model weights. Weights are found in three ways:
- **Command line:** a model file named on it, which is how Ollama's `llama-server` holds its blob.
- **Open files:** a model file the process has open or memory-mapped.
- **File content:** GGUF and safetensors files are recognised by their first bytes. Core ML, ONNX, TFLite and PyTorch files are recognised by name. GGUF headers also give the model's real name.

**Where the numbers come from.** GPU time comes from the IOKit registry. CPU, memory and Neural Engine figures come from `proc_pid_rusage`, which only works for your own processes.

**Limits:**
- Power covers the CPU only, because macOS does not attribute GPU energy to processes.
- Cloud AI apps do not appear.
- A report costs about 0.15 s of CPU.

## Measuring: axiom bench

`axiom bench` answers one question: does sharing one AI service make AI faster for you? Each workload runs three ways:
1. **No load:** interactive requests alone, as a baseline.
2. **Direct:** background clients and interactive requests all call the model server themselves, the way apps do today.
3. **Through axion:** the same traffic through a private `axion`, with the background clients at background priority.

For each, it reports interactive latency (p50, p95, max), background throughput, and the GPU busy share and AI memory from the activity monitor.

```sh
export AXIOM_EMBED_MODEL=nomic-embed-text AXIOM_LLM_MODEL=qwen2.5:3b-instruct
axiom bench                  # every workload the configured models allow, 20 s per phase
axiom bench embed --secs 30
```

| Workload | Background load | Interactive request |
|---|---|---|
| `embed` | One indexer embedding 128 passages per request | Embed one search query every 0.5 s |
| `generate` | Three apps each writing a paragraph, back to back | A one-word reply every 1 s |

Results on an Apple M1 (8 GB) with `qwen2.5:3b-instruct` and `nomic-embed-text`, served by Ollama 0.35 or by the built-in engine. Embed used 20 s phases; generate used 60 s phases (`--secs 60`):

| Workload | Backend | Interactive p95, direct | Interactive p95, through axion | Background throughput |
|---|---|---|---|---|
| embed | Ollama | 1.83 s | **124 ms** | ±0% |
| embed | built-in engine | 1.66 s | **275 ms** | ±0% |
| embed | built-in engine, batched embeddings | 945 ms | **38 ms** | 89.6 texts/s, against 57.6 before (+56%) |
| generate | Ollama | 13.66 s | **551 ms** | −12% |
| generate | built-in engine, sliced | 11.45 s | **583 ms** | −19% |
| generate | built-in engine, batched | (batched too) | **293 ms** | 0.47 replies/s, against 0.27 for Ollama direct (+74%) |

With no load, an interactive request takes about 20 ms (embed) and 100–150 ms (generate).

What this shows:
- **Embeddings.** A search query waits for at most one 16-text chunk instead of a whole 128-text batch. `EMBED_CHUNK` in `src/ai/ai.hpp` trades latency against throughput.
- **Generation.** A reply waits for at most one 8-token slice of the background answers, so its p95 drops from over 10 s to about 0.55 s. Most of the background loss is the interactive work itself: through axion about 43 replies got answered, against 6 direct. This test sends one interactive request per second, far more than real use.
- **Batching.** With the built-in engine, a question joins the running answers in one llama.cpp batch instead of taking turns. Its p95 (293 ms) is close to the no-load time (180 ms), and the background finishes 74% more work than Ollama serving the same clients one at a time, because one decode step serves every running answer. "Direct" is batched here too, because the engine itself batches; the comparison that matters is against the Ollama rows.
- **Slices on the engine vs on Ollama.** The two score about the same here, because these prompts are short, so re-reading one after an interruption is cheap. The engine keeps paused answers in memory, so its resume cost does not grow with the prompt: with a 600-token prompt, a resumed slice started in under half the time of the first one (`tests/engine_model.cpp`). What it adds is no model server to run, and a resume cost that does not depend on prompt length.
- **Preemption policy.** Pausing by cancelling the stream gave a slightly lower p95 (618 ms) but cost 75% of background throughput, because Ollama takes 0.4–1.3 s to cancel. Slices end cleanly instead.

**Check the no-load row first.** The numbers depend heavily on free memory. On the same Mac with 10 GB of swap in use, every phase got several times slower, the no-load baseline included. Small embedding chunks suffered most, because each one paged the model back in. If the no-load row is slower than usual, the machine is short of memory and the comparison is not meaningful.

## Device mesh

Pair two devices with a shared 32-byte key, then sync:

```sh
# device A
axiom mesh key                          # prints the key as hex and a QR code
axiom mesh serve 0.0.0.0:7777 --jobs    # --jobs also runs inference for peers

# device B
axiom mesh join <hex>
axiom mesh sync deviceA.local:7777
```

**What a sync does:**
- Objects are unioned.
- Edges are last-writer-wins.
- Deletions travel as tombstones.
- File names travel as `named` edges.

**Behind NAT.** Run a relay on any reachable machine. It only ever sees ciphertext. Give a comma-separated address list to fail over in order:

```sh
axiom mesh relay 0.0.0.0:7778                         # on a reachable box
axiom mesh serve relay://box.example.com:7778         # device A
axiom mesh sync 192.168.1.5:7777,relay://box.example.com:7778   # device B: LAN first
```

**Resource broker.** `AXIOM_OFFLOAD=<addr>` runs this device's inference on a peer that serves with `--jobs`, at background priority there. `AXIOM_AUDIO_SINK=<addr>` plays `--speak` on that peer. All mesh traffic is recorded in the egress audit log.

## Apps

An app is a directory with a `manifest.json`:

```json
{"name": "summarizer", "cmd": ["python3", "main.py"], "requires": ["search:tag=work", "generate"]}
```

Use `"wasm": "app.wasm"` instead of `cmd` for a WebAssembly app.

| Capability | Grants |
|---|---|
| `search` / `search:tag=<t>` | Search all objects, or only objects tagged `t` |
| `tag` / `tag:tag=<t>` | Tag any object, or only objects tagged `t` |
| `generate` | Use the LLM. Expires after one hour |
| `egress:<host>` | Fetch from one host. The egress firewall still has to approve |

**Installing and checking grants.** `axiom app install DIR` asks you about each capability. A non-interactive install grants nothing. Every call is checked against the grant table when it happens, so `axiom app revoke` takes effect immediately.

**Native apps** run under `sandbox-exec` on macOS or `bwrap` on Linux. They get no network, no writes, and no reads of `$AXIOM_HOME`, which also keeps them away from the daemon socket. On any other host, native apps refuse to run.

**Wasm apps** run in-process on wasmtime, with a fuel budget (500M units, about a second of CPU) and a 256 MiB memory cap, on any host.

**Protocol.** Apps talk to the broker in JSON lines: `{"id":1,"call":"search","args":{"q":"revenue"}}` is answered with `{"id":1,"ok":...}` or `{"id":1,"error":"..."}`. The calls are `search`, `tag`, `generate`, `fetch` and `log`. The header [`sdk/axiom_app.hpp`](sdk/axiom_app.hpp) wraps this for C++ (example: [`sdk/examples/hello.cpp`](sdk/examples/hello.cpp)):

```cpp
#include "axiom_app.hpp"

int main() {
    try {
        axiom::log(std::to_string(axiom::search("revenue").size()) + " hits");
    } catch (const std::exception& e) {
        axiom::log(std::string("search refused: ") + e.what());
    }
}
```

**Signed apps.** `axiom app sign DIR` signs a bundle with your publisher key (ed25519), and `axiom app trust KEY` trusts a publisher. A signed bundle needs a trusted publisher, and an update must come from the same publisher. An unsigned bundle can never replace a signed one.

## Egress firewall

Every outbound call from Axiom goes through `Egress::send`:
- Calls are denied by default.
- Destinations are allowed one by one.
- Model context (your data sent to a model) always asks first, and has a byte budget that defaults to 0.
- Every decision is written to an audit log in its own database, so a data rollback cannot erase it.

```sh
axiom egress allow api.example.com
axiom egress budget 20000
axiom ask "summarize Q3 docs" --cloud https://api.example.com/v1/summarize
axiom egress log
```

A `--cloud` endpoint receives `{"prompt": ...}` and must reply with `{"response": ...}`, the shape of Ollama's `/api/generate`.

## Configuration

| Variable | Purpose | Default |
|---|---|---|
| `AXIOM_HOME` | Data directory | `~/.axiom` |
| `AXIOM_LLM_MODEL` | LLM for summaries and query planning | unset: extractive summaries |
| `AXIOM_LLM_URL` | OpenAI-compatible server for the LLM | `http://localhost:11434` |
| `AXIOM_EMBED_MODEL` | Embedding model for semantic vectors | unset: lexical hash embeddings |
| `AXIOM_EMBED_URL` | OpenAI-compatible server for embeddings | `http://localhost:11434` |
| `AXIOM_OFFLOAD` | Run inference on a paired device (`host:port`, `relay://...`, or a comma list) | unset |
| `AXIOM_AUDIO_SINK` | Play `--speak` on a paired device | unset |
| `AXIOM_HTTP` | Address of the `axion` API | `127.0.0.1:7779` |
| `AXIOM_ENGINE_MODEL` | Chat model for the built-in engine: GGUF path or `ollama:NAME[:TAG]`. Takes precedence over `AXIOM_LLM_*` | unset |
| `AXIOM_ENGINE_EMBED` | Embedding model for the built-in engine, same form | unset: lexical hash embeddings |
| `AXIOM_ENGINE_IDLE` | Seconds without requests before the engine frees its contexts (models stay mapped) | `120` |
| `AXIOM_ENGINE_UNLOAD` | Seconds idle before the engine unloads its models (sooner under memory pressure) | `900` |
| `AXIOM_ENGINE_MEMORY` | Most memory, in MB, the engine plans to use, below what the machine has | unset |
| `AXIOM_ENGINE_CTX` | Tokens of context the engine's generations share (about 36 KB each for a 3B model) | `8192` |

macOS limits unix socket paths to 104 bytes, so keep `AXIOM_HOME` short.

## Data layout

Everything lives in `$AXIOM_HOME`:

| Path | Contents |
|---|---|
| `axiom.db` | Objects, graph edges and passage vectors (SQLite) |
| `snapshots/` | Copy-on-write snapshots of `axiom.db` |
| `egress.db` | Egress allowlist, budget and audit log (not touched by rollback) |
| `apps.db`, `apps/` | App grants, installs, trusted publishers and call audit; installed bundles |
| `daemon.db` | Hashes of `axion` API keys |
| `mesh.key`, `publisher.key` | Mesh key and app signing key (mode 0600) |
| `axion.sock`, `axion.log` | Daemon socket (mode 0600) and the LaunchAgent's log |

## Security model

| Boundary | Protection |
|---|---|
| Apps and your data | OS sandbox, deny-by-default capabilities checked on every call, immediate revocation, a one-hour lifetime for model access, signed bundles |
| Your data and the network | Egress firewall: allowlist, approval and byte budget for model context, audit log that survives rollback |
| Other programs and the AI service | Socket only your user can open; per-client API keys on a loopback port, which also blocks web pages from using it; keys stored as hashes and limited to inference |
| Your devices and the network | Noise NNpsk0 with a pre-shared key, so traffic is encrypted, authenticated and forward-secret; relays see only ciphertext |
| Mistakes | Snapshots and rollback; the audit log is kept separately, so a rollback cannot erase it |

The full threat model is in [`specs/security/`](specs/security/).

## Design rules

These keep the layer portable to another kernel:

1. All OS access goes through the `platform` module. Other modules never touch `std::filesystem`, processes or sockets.
2. Sockets, randomness and sandboxed processes also live in `platform`.
3. Inference goes through the `NpuBackend` interface. A vendor NPU backend implements it (see [`specs/build/hardware-support.md`](specs/build/hardware-support.md)).
4. Egress goes only through `Egress::send`, and its audit log lives in its own database.
5. Decisions on the open design questions are recorded in [`specs/open/open-questions.md`](specs/open/open-questions.md), in the "Decisions" section.

## Testing

`ctest --test-dir build --output-on-failure` runs these gate tests (each is one executable in `build/bin/test_*`). The apps and monitor tests need macOS for the sandbox and the IOKit registry.

| Test | Covers |
|---|---|
| `tests/gate.cpp` | End to end: import, planner, hybrid search, egress firewall, NRM priority, aging and preemption |
| `tests/apps.cpp` | Sandbox escapes (writes, reads, network, the daemon socket), grants, scoped and expiring capabilities, revocation, wasm apps, signing |
| `tests/daemon.cpp` | Priority across processes, per-tier queue waits, per-client accounting, API keys, embeddings, chat, streaming, malformed requests, revocation |
| `tests/engine_model.cpp` | With `AXIOM_ENGINE_MODEL` / `AXIOM_ENGINE_EMBED` set: answers built from slices, a paused answer surviving other work, a resume that skips re-reading the prompt, reloading after an idle unload, and a quick answer joining three running ones in one batch, a 3,000-token prompt, and batched embeddings matching single ones |
| `tests/bench.cpp` | Against a one-slot model server, interactive p95 through `axion` is at least twice as low as direct, while background work still progresses |
| `tests/monitor.cpp` | A process holding a model shows up with its counters |
| `tests/mesh.cpp` | Merges in any order, tombstones, tampered objects, dimension mismatch, relay failover, offload |
| `tests/nrm.cpp` | NRM preemption, slices, prefill steps, resume and cancel |
| `tests/units.cpp` | Planner refinement, engine load plans, GGUF and model detection, IOKit and vm_stat parsing, SDK reply handling, BLAKE2s vectors |

## Status and roadmap

**Built:**

| Plane | What exists |
|---|---|
| P2 data | Objects, graph, tombstones, snapshots |
| P3 AI core | NRM with sliced, preemptible generation; built-in llama.cpp engine with batching and on-demand loading; planner; summarizer; egress firewall; `axion` with token streaming and scheduling accounting; AI activity monitor; `axiom bench` |
| P4 mesh | Pairing, sync, relay, failover, session roaming, resource broker |
| P5 session | CLI, TUI, briefing |
| P6 runtime | Capability broker, native and wasm apps, C++ SDK, signing |

**Not built:**
- The kernel and drivers (P0/P1, deferred by decision)
- UDP hole punching
- MPTCP and cellular failover
- Credit limits for the broker
- Swift and Kotlin SDKs
- WebGPU and WebNN for wasm apps
- A hosted app catalog
- Gaze-based audio routing
- A compositor

**Known gaps:**
- **Offline embeddings are lexical.** Semantic search needs a model server.
- **Resuming costs a re-read on Ollama.** After an interruption, a paused generation's context is read again. The built-in engine keeps it in memory instead.
- **Engine limits.** It runs at most 4 generations at once. They share one context (`AXIOM_ENGINE_CTX`, default 8192 tokens): any one answer may use all of it, up to the model's trained length. When it fills, paused answers are dropped first; only if the running ones alone fill it does the longest one end with an error. Sampling settings are fixed, and it needs a chat template that llama.cpp knows.
- **The daemon's API is simplified.** It flattens chat roles into one prompt.
- **Backends without streaming can't be paused.** A generation on a backend that cannot stream (a paired device, for example) runs to the end.
- **Snapshots are only O(1) on copy-on-write filesystems.**
- **The Linux sandbox is untested.**
- **The daemon runs on macOS only.** There is no Linux or Windows service for `axion` yet.

**Next steps:**
1. **Notarize.** The `.dmg` exists (`packaging/macos/build-dmg.sh`); shipping it to other Macs needs a Developer ID and notarization, which the script already supports.
2. **Windows.** Port the `platform` module and ship an `.exe` installer.
3. **Reach more AI apps.**
   - Serve the Ollama and LM Studio ports, identifying each caller by its process.
   - Add a Network Extension that makes the egress firewall system-wide for cloud AI apps.
   - On Linux, use eBPF, cgroups and GPU scheduler priorities to capture every local AI workload.

## Repository layout

```
.
├── CMakeLists.txt          build, dependencies and tests
├── README.md               this file
├── CLAUDE.md               working notes for coding agents: run commands, rules, module map
├── packaging/macos/        build-dmg.sh, the app's Info.plist and its first-launch setup
├── axiom-blueprint.html    visual overview of the blueprint (open in a browser)
├── src/
│   ├── util/               shared helpers: errors, JSON lookups, channels, SQLite wrapper
│   ├── platform/           host OS access; the only module that touches the OS
│   ├── data/               P2: object store, graph, vectors, snapshots
│   ├── ai/                 P3: NRM, planner, summarizer, egress firewall
│   ├── mesh/               P4: device mesh, Noise channel and resource broker
│   ├── shell/              P5/P6: CLI, TUI, apps, axion, AI monitor
│   └── engine/             P3: llama.cpp in-process (Metal)
├── sdk/                    P6: header-only SDK for app authors, and an example app
├── tests/                  gate tests
├── tools/localcode.py      edit any codebase with a local Ollama model
└── specs/                  the blueprint
    ├── MASTER.md           index and cross-references; start here
    ├── planes/             P0 to P6
    ├── core/ data/ ai/ mesh/ session/ security/ build/
    └── open/               open questions, decisions, trade-offs, glossary
```

## License

No license has been chosen yet.
