#!/usr/bin/env python3
"""localcode: edit a codebase with a local Ollama model, and switch models while you work.

    ollama serve                                      # in another terminal
    cd any/project
    localcode.py [--model NAME] [FILE[:FROM-TO] ...]

It works on the git repository you are in, or on the current folder when there is none.

Without files it is an agent: the model searches, reads, edits and runs commands by itself to do what you ask.
With files (arguments or /add) the model sees and changes only those, which suits small models best.
Every edit is shown as a diff and every command the agent wants is shown too; both happen only after you type y.
Nothing is committed. `--selftest` checks the edit logic without a model.
"""
import argparse
import ast
import difflib
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path

HELP = """  /add FILE[:FROM-TO] ...  show files (or a line range of a big file) to the model
  /drop [FILE ...]         stop showing files (all without a name)
  /files                   list added files and their size
  /find TEXT               search the repository, to know what to add
  /model [NAME|NUMBER]     list the installed models, or switch
  /ask QUESTION            ask about the added files; never edits
  /run COMMAND             run a command; if it fails, its output goes with your next message
  /undo                    revert the last applied reply
  /clear                   forget the conversation
  /quit                    leave
Anything else is a request: for the added files, or with none added, for the agent, which finds the code itself."""

ASK = "You are a careful programmer. Answer the question about the given files, briefly and in plain words."

SYSTEM = """You are a careful programmer. You are given files and a request.
To change a file, answer with one or more edit blocks in exactly this format:

FILE: path/to/file
<<<<<<< SEARCH
lines copied exactly from the file
=======
the lines that replace them
>>>>>>> REPLACE

Rules:
- SEARCH must be copied character for character from the file, and must be long enough to appear only once.
- Keep blocks small: only the lines that change and a line or two around them. Never repeat a whole file.
- To insert, put an existing line in SEARCH, and that line plus the new ones in the replacement.
- To create a file, leave SEARCH empty.
- Change only what the request asks for. Say in one sentence what you changed."""

AGENT = """You are a coding agent working in a project folder. Use the tools to do what the user asks.
- Find the code first: search for a name or text, then read those lines. Never guess paths, names or line numbers.
- To change code, call edit with the line range you read and a precise description of the change.
- After a tool result, either call the next tool or, when the task is done, answer in one or two plain sentences.
- Answer questions from what you read. Do not edit unless the user asks for a change."""


def tool(name, about, required, **params):
    props = {k: {"type": t, "description": d} for k, (t, d) in params.items()}
    return {"type": "function", "function": {"name": name, "description": about, "parameters": {
        "type": "object", "properties": props, "required": required.split()}}}


TOOLS = [
    tool("search", "Search all files for an exact text. Returns path:line: matches.", "text",
         text=("string", "a short text, such as a function name")),
    tool("list_files", "List the project's files whose path contains a text.", "",
         contains=("string", "part of the path; empty lists all")),
    tool("read", "Read lines of a file, with line numbers.", "path",
         path=("string", "file path"), from_line=("integer", "first line"), to_line=("integer", "last line")),
    tool("edit", "Change a range of lines in an existing file. The user reviews the diff.", "path from_line to_line change",
         path=("string", "file path"), from_line=("integer", "first line of the code to change"),
         to_line=("integer", "last line of the code to change"), change=("string", "what to change, precisely")),
    tool("create", "Create a new file. The user reviews it.", "path content",
         path=("string", "file path"), content=("string", "the whole file")),
    tool("run", "Run a shell command in the project folder, such as its tests. The user approves it.", "command",
         command=("string", "the command")),
]
STEPS = 15  # tool calls for one request
READ = 120  # most lines one read returns

# A worked example, sent as past messages: small models copy its shape far better than they follow rules.
EXAMPLE = [
    {"role": "user", "content": """FILE: demo/area.cpp
```
#include "area.hpp"

int area(int w, int h) {
    int result = w * h;
    log(result);
    return result;
}
```

REQUEST: Return 0 when w is negative, and do not log."""},
    {"role": "assistant", "content": """FILE: demo/area.cpp
<<<<<<< SEARCH
int area(int w, int h) {
    int result = w * h;
    log(result);
=======
int area(int w, int h) {
    if (w < 0) return 0;
    int result = w * h;
>>>>>>> REPLACE

`area` now returns 0 for a negative width and no longer logs."""},
]

# What a model that ignores the format sends instead: the shown code again, changed.
WHOLE = re.compile(r"^\W*FILE:\s*[`*]*([^\s`*]+)[^\n]*\n+```[^\n]*\n(.*?)^```", re.S | re.M)
BLOCK = re.compile(r"^<{5,} ?SEARCH[^\n]*\n(.*?)^={5,}[ \t]*\n(.*?)^>{5,} ?REPLACE", re.S | re.M)
KEEP = 4  # past messages sent along with a request
REPLY = 2048  # context tokens left for the answer


class Bad(Exception):
    """A problem to show the user (or to send back to the model)."""


def tokens(text):
    # ponytail: 3 characters a token overestimates code a little; ask the tokenizer if the budget gets tight
    return len(text) // 3 + 1


# --- edits ---------------------------------------------------------------------------------------------

def parse(reply, only=None):
    """The (path, search, replace) blocks of a reply. `only`: the path to assume when a block names none."""
    out = []
    end = 0
    for m in BLOCK.finditer(reply):
        path = None
        for line in reversed(reply[end:m.start()].splitlines()[-4:]):
            if f := re.match(r"\W*FILE:\s*[`*]*([^\s`*]+)", line):
                path = f[1]
                break
        path = path or (out[-1][0] if out else only)
        if not path:
            raise Bad("an edit block has no FILE: line")
        out.append((path, m[1], m[2]))
        end = m.end()
    if len(out) < len(re.findall(r"^<{5,} ?SEARCH", reply, re.M)):
        raise Bad("an edit block is incomplete")
    return out


# Another common slip: one block holding only the new code, without the ======= line.
HALF = re.compile(r"^<{5,} ?SEARCH[^\n]*\n((?:(?!={5,}|<{5,}|>{5,}).*\n)+)>{5,} ?REPLACE", re.M)


def rewrite(text, new):
    """`text` with the span that starts and ends with the same lines as `new` replaced by `new`."""
    lines, want = text.splitlines(True), new.strip("\n").splitlines()
    if len(want) < 2:
        raise Bad("the ======= line is missing")
    first = want[0].strip()
    starts = [i for i, s in enumerate(lines) if s.strip() == first]
    if len(starts) != 1:
        raise Bad("the ======= line is missing")
    ends = [j for j in range(starts[0] + 1, len(lines)) if lines[j].rstrip() == want[-1].rstrip()]
    if not ends:
        raise Bad("the ======= line is missing")
    # several lines can equal the last one (a brace): take the end that keeps the most lines unchanged
    ratio = lambda j: difflib.SequenceMatcher(None, [s.strip() for s in lines[starts[0]:j + 1]], [s.strip() for s in want], False).ratio()
    end = max(ends[:50], key=ratio)
    return "".join(lines[:starts[0]] + [s + "\n" for s in want] + lines[end + 1:])


def nearest(lines, want):
    """Names the first line that differs at the best partial match, so the model can correct it."""
    have = [s.strip() for s in lines]
    score, at = max(((sum(a == b for a, b in zip(have[i:], want)), -i) for i in range(len(have))), default=(0, 0))
    if not score:
        return "; copy the lines exactly"
    a, b = next(((a, b) for a, b in zip(have[-at:], want) if a != b), ("(end of file)", want[-1]))
    return f". The file has `{a}` where you wrote `{b}`"


def apply(text, search, replace):
    """`text` with the one place that matches `search` replaced. Falls back to matching without indentation."""
    if not search.strip():
        raise Bad("SEARCH is empty, but the file exists")
    n = text.count(search)
    if n == 1:
        return text.replace(search, replace)
    if n > 1:
        raise Bad(f"SEARCH matches {n} places; include more lines around the change")
    lines, want = text.splitlines(True), [s.strip() for s in search.strip("\n").splitlines()]
    hits = [i for i in range(len(lines) - len(want) + 1) if [s.strip() for s in lines[i:i + len(want)]] == want]
    if len(hits) != 1:
        raise Bad("SEARCH does not match the file" + nearest(lines, want) if not hits else
                  f"SEARCH matches {len(hits)} places; include more lines around the change")
    at = hits[0]
    pad = lambda s: s[:len(s) - len(s.lstrip())]
    k = next(i for i, s in enumerate(want) if s)
    have, got = pad(lines[at + k]), pad(search.strip("\n").splitlines()[k])
    new = []
    for s in replace.strip("\n").splitlines():
        if s.strip() and have != got:
            s = have + s[len(got):] if s.startswith(got) else have + s.lstrip()
        new.append(s + "\n")
    return "".join(lines[:at] + new + lines[at + len(want):])


DOCS = (".md", ".txt", ".html", ".json", ".rst", ".csv", ".lock", ".svg")
NOISE = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])\'|//[^\n]*|/\*.*?\*/', re.S)
BRACES = (".c", ".cc", ".cpp", ".h", ".hpp", ".m", ".mm", ".java", ".js", ".mjs", ".jsx", ".ts", ".tsx", ".go", ".rs", ".swift", ".kt",
          ".cs", ".php", ".css", ".scss")


def problem(rel, text):
    """What is plainly wrong with a file, judged without running anything, or None."""
    ext = Path(rel).suffix.lower()
    try:
        if ext == ".py":
            ast.parse(text)
        elif ext == ".json":
            json.loads(text)
    except (SyntaxError, ValueError) as e:
        return f"line {getattr(e, 'lineno', '?')}: {getattr(e, 'msg', e)}"
    if ext in BRACES:
        # ponytail: counts brackets only; run the project's compiler with /run to find everything else
        code = NOISE.sub("", text)
        for a, b in ("{}", "()", "[]"):
            if code.count(a) != code.count(b):
                return f"{code.count(a)} `{a}` but {code.count(b)} `{b}`"
    return None


class Repo:
    def __init__(self, root):
        self.root = Path(root).resolve()
        self.files = {}  # relative path -> None or (from, to), 1-based inclusive
        self.undo = []  # per applied reply: {relative path: old text, None for a new file}

    def rel(self, name, base=None):
        p = ((base or self.root) / name).resolve()
        if not p.is_relative_to(self.root) or ".git" in p.relative_to(self.root).parts:
            raise Bad(f"{name} is outside this project")
        return str(p.relative_to(self.root))

    def read(self, rel):
        try:
            with open(self.root / rel, encoding="utf-8", newline="") as f:
                return f.read()
        except (OSError, UnicodeDecodeError) as e:
            raise Bad(f"cannot read {rel}: {e}")

    def write(self, rel, text):
        p = self.root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        with open(p, "w", encoding="utf-8", newline="") as f:
            f.write(text)

    def add(self, spec):
        m = re.fullmatch(r"(.+?):(\d+)-(\d+)", spec)
        name, span = (m[1], (int(m[2]), int(m[3]))) if m else (spec, None)
        # a path as typed in this directory, else from the repository root
        rel = self.rel(name, Path.cwd() if (Path.cwd() / name).is_file() else None)
        n = len(self.read(rel).splitlines())
        if span and not 1 <= span[0] <= span[1] <= n:
            raise Bad(f"{rel} has {n} lines")
        self.files[rel] = span
        return rel

    def shown(self, rel):
        text, span = self.read(rel), self.files[rel]
        return "".join(text.splitlines(True)[span[0] - 1:span[1]]) if span else text

    def prompt(self):
        out = ""
        for rel, span in self.files.items():
            part = f" (lines {span[0]} to {span[1]} only)" if span else ""
            out += f"FILE: {rel}{part}\n```\n{self.shown(rel).rstrip()}\n```\n\n"
        return out

    def plan(self, reply):
        """The new text of each file a reply changes: all of its blocks, or an error."""
        only = next(iter(self.files)) if len(self.files) == 1 else None
        new = {}
        half = HALF.findall(reply)
        if len(half) == 1 and only and not BLOCK.search(reply):
            new[only] = rewrite(self.read(only), half[0])
            blocks = []
        else:
            blocks = parse(reply, only)
        if not blocks and not new:
            for m in WHOLE.finditer(reply):
                rel = self.rel(m[1])
                if rel not in self.files:
                    raise Bad(f"{rel} was not added (/add {rel})")
                if rel in new:
                    raise Bad(f"{rel} is rewritten twice")
                lines, (a, b) = self.read(rel).splitlines(True), self.files[rel] or (1, None)
                new[rel] = "".join(lines[:a - 1]) + m[2] + "".join(lines[b:] if b else [])
        for name, search, replace in blocks:
            rel = self.rel(name)
            exists = (self.root / rel).exists()
            if rel not in new and not exists:
                if search.strip():
                    raise Bad(f"{rel} does not exist")
                new[rel] = replace
                continue
            if exists and rel not in self.files:
                raise Bad(f"{rel} was not added (/add {rel})")
            try:
                new[rel] = apply(new.get(rel) if rel in new else self.read(rel), search, replace)
            except Bad as e:
                raise Bad(f"{rel}: {e}")
        return {r: t for r, t in new.items() if not (self.root / r).exists() or t != self.read(r)}

    def broken(self, new):
        """The first problem a change brings into a file that had none (a file already failing is not judged)."""
        for rel, text in new.items():
            if (why := problem(rel, text)) and not ((self.root / rel).exists() and problem(rel, self.read(rel))):
                return f"{rel} would no longer be valid: {why}"
        return None

    def commit(self, new):
        self.undo.append({r: (self.read(r) if (self.root / r).exists() else None, t) for r, t in new.items()})
        for rel, text in new.items():
            self.write(rel, text)
            if self.files.get(rel):  # line numbers moved: keep the range over the same code
                a, b = self.files[rel]
                grown = len(text.splitlines()) - len(self.undo[-1][rel][0].splitlines())
                self.files[rel] = (a, max(a, b + grown))
            else:
                self.files[rel] = None

    def revert(self):
        if not self.undo:
            raise Bad("nothing to undo")
        for rel, (old, new) in self.undo[-1].items():
            if not (self.root / rel).exists() or self.read(rel) != new:
                raise Bad(f"{rel} changed since that edit; undo it by hand (git diff)")
        done = self.undo.pop()
        for rel, (old, new) in done.items():
            if old is None:
                (self.root / rel).unlink()
                self.files.pop(rel, None)
            else:
                self.write(rel, old)
                if self.files.get(rel):
                    a, b = self.files[rel]
                    self.files[rel] = (a, max(a, b + len(old.splitlines()) - len(new.splitlines())))
        return list(done)


# --- model ---------------------------------------------------------------------------------------------

class Ollama:
    def __init__(self, ctx):
        host = os.environ.get("OLLAMA_HOST") or "127.0.0.1:11434"
        self.url = host if "://" in host else "http://" + host
        self.ctx = ctx
        self.known = {}

    def can(self, model, what):
        if model not in self.known:
            with self.open("/api/show", {"model": model}, 30) as r:
                self.known[model] = json.load(r).get("capabilities") or []
        return what in self.known[model]

    def open(self, path, body=None, timeout=600):
        req = urllib.request.Request(self.url + path, json.dumps(body).encode() if body else None,
                                     {"Content-Type": "application/json"})
        try:
            return urllib.request.urlopen(req, timeout=timeout)
        except urllib.error.HTTPError as e:
            raise Bad(f"Ollama: {e.read().decode(errors='replace')[:300]}")
        except OSError as e:
            raise Bad(f"no Ollama at {self.url} ({e}); start it with `ollama serve`")

    def models(self):
        with self.open("/api/tags", timeout=10) as r:
            found = json.load(r)["models"]
        return sorted((m["name"], m["size"]) for m in found if "embed" not in m["name"])

    def unload(self, model):
        with self.open("/api/generate", {"model": model, "keep_alive": 0}, 60) as r:
            r.read()

    def chat(self, model, messages, out, tools=None, calls=None):
        """Streams an answer and returns its text; tool calls are appended to `calls`."""
        if tools and not self.can(model, "tools"):
            messages, tools = plain(messages, tools), None
        body = {**({"tools": tools} if tools else {}),
                **({"think": False} if self.can(model, "thinking") else {}),  # slow, and it eats the small context
                "model": model, "messages": messages, "stream": True,
                "options": {"num_ctx": self.ctx, "temperature": 0.1, "num_predict": REPLY}}
        text, thinking = "", False
        with self.open("/api/chat", body) as r:
            for line in r:
                d = json.loads(line)
                if "error" in d:
                    raise Bad(f"Ollama: {d['error']}")
                m = d.get("message", {})
                if m.get("thinking") and not thinking:
                    thinking = True
                    out("(thinking)\n")
                if calls is not None:
                    calls += [c["function"] for c in m.get("tool_calls") or []]
                out(m.get("content", ""))
                text += m.get("content", "")
                if d.get("done"):
                    out("\n")
                    if d.get("done_reason") == "length":
                        raise Bad("the answer was cut off; ask for a smaller change")
                    return re.sub(r"<think>.*?</think>", "", text, flags=re.S)
        raise Bad("the answer ended early")


# --- session -------------------------------------------------------------------------------------------

def paint(line):
    code = {"+": 32, "-": 31, "@": 36}.get(line[:1])
    return f"\033[{code}m{line}\033[0m" if code and sys.stdout.isatty() else line


def show(repo, new):
    for rel, text in new.items():
        old = repo.read(rel) if (repo.root / rel).exists() else ""
        for line in difflib.unified_diff(old.splitlines(), text.splitlines(), rel, rel, lineterm=""):
            print(paint(line))


def plain(messages, tools):
    """The same conversation for a model without tool support: tools described in words, results as user messages."""
    about = "\n".join(f"- {f['name']}({', '.join(f['parameters']['properties'])}): {f['description']}" for f in (t["function"] for t in tools))
    out = []
    for m in messages:
        if m["role"] == "system":
            m = {"role": "system", "content": f"""{m['content']}

Tools:
{about}
To call a tool, answer with only one line of JSON and nothing else, for example:
{{"name": "search", "arguments": {{"text": "main"}}}}
You then get its result. When the task is done, answer in plain words without JSON."""}
        elif m["role"] == "tool":
            m = {"role": "user", "content": f"Result of {m['tool_name']}:\n{m['content']}"}
        elif m.get("tool_calls"):
            m = {"role": "assistant", "content": "\n".join(json.dumps(c["function"]) for c in m["tool_calls"])}
        out.append(m)
    return out


def spoken(reply):
    """Tool calls a model wrote as JSON text instead of making them."""
    out = []
    for m in re.finditer(r"\{", reply):
        try:
            d, _ = json.JSONDecoder().raw_decode(reply[m.start():])
        except ValueError:
            continue
        if isinstance(d.get("name"), str) and isinstance(d.get("arguments"), dict):
            out.append({"name": d["name"], "arguments": d["arguments"]})
    return out


# Best first, measured on an 8 GB M1 (README, "Edit code with a local model").
BEST = ("qwen3:4b-instruct", "qwen2.5-coder:3b", "qwen2.5:3b-instruct")


def favourite(found):
    names = [n for n, _ in found]
    return next((b for b in BEST if b in names), min(found, key=lambda m: m[1])[0])


class Session:
    def __init__(self, repo, llm, model):
        self.repo, self.llm, self.model = repo, llm, model
        self.history, self.failure = [], ""

    def out(self, s):
        print(s, end="", flush=True)

    def messages(self, request, edit=True, past=True):
        ask = self.repo.prompt() + ("REQUEST: " if edit else "QUESTION: ") + request
        lead = [{"role": "system", "content": SYSTEM}, *EXAMPLE] if edit else [{"role": "system", "content": ASK}]
        base = sum(tokens(m["content"]) for m in lead) + tokens(ask) + REPLY
        if base > self.llm.ctx:
            raise Bad(f"about {base} tokens do not fit the {self.llm.ctx}-token context. /drop files, add a range "
                      "(/add FILE:FROM-TO), or restart with a larger --ctx (needs more memory)")
        past = self.history[-KEEP:] if past else []
        while past and base + sum(tokens(m["content"]) for m in past) > self.llm.ctx:
            past = past[2:]
        return [*lead, *past, {"role": "user", "content": ask}]

    def ask(self, text):
        reply = self.llm.chat(self.model, self.messages(text + self.failure, edit=False), self.out)
        self.history += [{"role": "user", "content": text}, {"role": "assistant", "content": reply}]

    def confirm(self, new):
        """Shows a change and writes it if the user agrees."""
        show(self.repo, new)
        if why := self.repo.broken(new):
            print(paint(f"- WARNING: {why}"))
        if input("Apply? [y/N] ").strip().lower() not in ("y", "yes"):
            print("not applied")
            return False
        self.repo.commit(new)
        print("applied: " + ", ".join(new) + "  (/undo reverts)")
        return True

    def propose(self, full, past=True):
        """Asks for an edit of the added files. Returns the reply and what became of it: True (applied), False
        (rejected) or None (it changes nothing)."""
        reply = self.llm.chat(self.model, self.messages(full, past=past), self.out)
        try:
            new = self.repo.plan(reply)
            if why := self.repo.broken(new):
                raise Bad(why)
        except Bad as e:  # one more try, told what was wrong
            print(f"[bad edit: {e}. Asking again]")
            again = f"{full}\n\nYour last answer could not be used: {e}. Answer again with corrected edit blocks."
            reply = self.llm.chat(self.model, self.messages(again, past=past), self.out)
            new = self.repo.plan(reply)
        return reply, self.confirm(new) if new else None

    def request(self, text):
        reply, done = self.propose(text + self.failure)
        self.failure = ""
        if done is None and (BLOCK.search(reply) or WHOLE.search(reply)):
            print("[the edit changes nothing]")
        note = "\n(The user rejected this edit; the files are unchanged.)" if done is False else ""
        self.history += [{"role": "user", "content": text}, {"role": "assistant", "content": reply + note}]

    # --- agent

    def grep(self, text):
        r = subprocess.run(["git", "grep", "-nIF", self.scope(), "-e", text], cwd=self.repo.root, capture_output=True, text=True, errors="replace")
        return sorted(r.stdout.splitlines(), key=lambda h: h.split(":", 1)[0].lower().endswith(DOCS))  # code before docs

    def together(self, text):
        """Code files that contain every word of a phrase, for a search that found the phrase in no code."""
        words = text.split()
        if len(words) < 2:
            return []
        args = [x for w in words for x in ("-e", w)]
        r = subprocess.run(["git", "grep", "-lIiF", "--all-match", self.scope(), *args], cwd=self.repo.root, capture_output=True, text=True, errors="replace")
        return [f for f in r.stdout.splitlines() if not f.lower().endswith(DOCS)][:8]

    def names(self):
        if self.scope() == "--untracked":
            r = subprocess.run(["git", "ls-files", "-co", "--exclude-standard"], cwd=self.repo.root, capture_output=True, text=True)
            return r.stdout.splitlines()
        return sorted(str(Path(d, f).relative_to(self.repo.root)) for d, dirs, fs in os.walk(self.repo.root)
                      if not dirs.sort() for f in fs if not any(p.startswith(".") for p in Path(d).relative_to(self.repo.root).parts))

    def defined(self, word):
        """(path, line) where `word` looks defined: a guess by the shape of the line, for any language."""
        w = re.escape(word)
        shape = re.compile(rf"\b(def|class|fn|func|function|struct|enum|interface|type|trait|namespace)\s+{w}\b"
                           rf"|^[^\s#/*].*\b{w}\s*\([^;]*$|\b(const|let|var)\s+{w}\s*=")
        for hit in self.grep(word):
            path, line, code = (hit.split(":", 2) + ["", ""])[:3]
            if line.isdigit() and shape.search(code) and not path.lower().endswith(DOCS):
                return path, int(line)
        return None

    def numbered(self, rel, lo, hi):
        lines = self.repo.read(rel).splitlines()
        hi = min(hi, len(lines), lo + READ - 1)
        return "\n".join(f"{i}: {lines[i - 1][:200]}" for i in range(lo, hi + 1)) + f"\n(lines {lo} to {hi} of {len(lines)} in {rel})"

    def hints(self, text):
        """Code the request names, looked up beforehand: small models often guess instead of searching."""
        out = []
        for word in dict.fromkeys(re.findall(r"[A-Za-z_]\w{2,}", text)):
            if len(out) < 2 and (at := self.defined(word)):
                print(paint(f"@ found {word} at {at[0]}:{at[1]}"))
                out.append(f"{word} is defined at {at[0]}:{at[1]}:\n" + self.numbered(at[0], at[1], at[1] + 24))
        return "\n\n[Found in the project]\n" + "\n\n".join(out) if out else ""

    def place(self, name):
        """The project file a model means: small models drop leading folders."""
        rel = self.repo.rel(name)
        if (self.repo.root / rel).is_file():
            return rel
        same = [n for n in self.names() if n.endswith("/" + rel)]
        if len(same) != 1:
            raise Bad(f"no file {name}" + (f"; did you mean {', '.join(same[:5])}?" if same else "; search or list_files finds paths"))
        return same[0]

    def act(self, name, a, goal=""):
        """Runs one tool call of the agent and returns what to tell it."""
        need = next((t["function"]["parameters"]["required"] for t in TOOLS if t["function"]["name"] == name), None)
        if need is None:
            raise Bad(f"there is no tool {name}")
        if missing := [k for k in need if a.get(k) in (None, "")]:
            raise Bad(f"{name} needs {', '.join(missing)}")
        if name == "search":
            hits, at = self.grep(str(a["text"])), self.defined(str(a["text"]))
            if all(h.split(":", 1)[0].lower().endswith(DOCS) for h in hits) and (code := self.together(str(a["text"]))):
                return "Code files with all these words:\n" + "\n".join(code) + "\n\nOther matches:\n" + ("\n".join(h[:160] for h in hits[:8]) or "none")
            found = "\n".join(h[:160] for h in hits[:20]) + (f"\n... {len(hits) - 20} more" if len(hits) > 20 else "")
            return (found or "no match; try one shorter word") + (f"\n\nDefinition:\n{self.numbered(at[0], at[1], at[1] + 24)}" if at else "")
        if name == "list_files":
            found = [n for n in self.names() if str(a.get("contains") or "").lower() in n.lower()]
            return "\n".join(found[:60]) + (f"\n... {len(found) - 60} more" if len(found) > 60 else "") or "no such file"
        if name == "run":
            print(f"$ {a['command']}")
            if input("Run? [y/N] ").strip().lower() not in ("y", "yes"):
                return "The user did not allow this command."
            return self.shell(str(a["command"]), 2000)
        if name == "create":
            rel = self.repo.rel(str(a["path"]))
            if (self.repo.root / rel).exists():
                raise Bad(f"{rel} exists; use edit")
            text = str(a["content"])
            return f"created {rel}" if self.confirm({rel: text if text.endswith("\n") else text + "\n"}) else "The user rejected this file."
        rel = self.place(str(a["path"]))
        lines = self.repo.read(rel).splitlines()
        try:
            lo = int(a.get("from_line") or 1)
            hi = int(a.get("to_line") or lo + READ - 1)
        except (TypeError, ValueError):
            raise Bad("from_line and to_line must be numbers")
        if not 1 <= lo <= len(lines) or hi < lo:
            raise Bad(f"{rel} has lines 1 to {len(lines)}")
        if name == "read":
            return self.numbered(rel, lo, hi)
        # edit: a separate, short conversation that sees only these lines and a few around them
        span = (max(1, lo - 3), min(len(lines), max(hi + 3, lo + 15)))
        before, self.repo.files = self.repo.files, {rel: span}
        try:
            _, done = self.propose(f"{a['change']}\n(This is part of the user's request: {goal})" if goal else str(a["change"]), past=False)
        finally:
            self.repo.files = before
        return {True: f"applied to {rel}; line numbers may have moved", False: "The user rejected this edit. Stop and ask what to change.",
                None: "The edit changed nothing."}[done]

    def agent(self, text):
        msgs = [*self.history[-KEEP:], {"role": "user", "content": text + self.failure + self.hints(text)}]
        self.failure, seen, nudged = "", [], False
        fixed = tokens(AGENT) + tokens(json.dumps(TOOLS)) + REPLY
        for _ in range(STEPS):
            # make room: forget old tool results first, then the oldest messages
            for m in msgs[:-1]:
                if fixed + sum(tokens(json.dumps(x)) for x in msgs) <= self.llm.ctx:
                    break
                if m["role"] == "tool":
                    m["content"] = "(old result removed; call the tool again if you need it)"
            if fixed + sum(tokens(json.dumps(x)) for x in msgs) > self.llm.ctx:
                raise Bad(f"the task does not fit the {self.llm.ctx}-token context; ask for a smaller step or raise --ctx")
            calls = []
            reply = self.llm.chat(self.model, [{"role": "system", "content": AGENT}, *msgs], self.out, TOOLS, calls)
            calls = calls or spoken(reply)
            if not calls and not nudged and msgs[-1]["role"] == "tool" and msgs[-1]["content"].startswith("error:"):
                nudged = True
                msgs += [{"role": "assistant", "content": reply}, {"role": "user", "content": "That call failed. Make the corrected tool call now, or say why it cannot be done."}]
                continue
            if not calls:
                self.history += [{"role": "user", "content": text}, {"role": "assistant", "content": reply}]
                return
            msgs.append({"role": "assistant", "content": reply, "tool_calls": [{"function": c} for c in calls]})
            for c in calls:
                name, args = c.get("name", ""), c.get("arguments") or {}
                print(paint("@ " + name + " " + " ".join(f"{k}={str(v)[:80]!r}" for k, v in args.items())))
                try:
                    if seen[-2:] == [(name, args)] * 2:
                        raise Bad("you already made this call twice; do something else or answer")
                    seen.append((name, args))
                    result = self.act(name, args, text)
                except (Bad, OSError) as e:
                    result = f"error: {e}"
                    print(f"  {result}")
                msgs.append({"role": "tool", "tool_name": name, "content": result})
        print(f"[stopped after {STEPS} steps; say \"continue\" with what is left to do]")

    def shell(self, command, keep):
        r = subprocess.run(command, shell=True, cwd=self.repo.root, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, errors="replace")
        print(r.stdout[-4000:], end="")
        print(f"[exit {r.returncode}]")
        return f"exit code {r.returncode}\n{r.stdout[-keep:]}"

    def pick(self, name):
        found = self.llm.models()
        names = [n for n, _ in found]
        if not name:
            for i, (n, size) in enumerate(found, 1):
                print(f" {'*' if n == self.model else ' '} {i}  {n}  {size / 1e9:.1f} GB")
            print("  /model NUMBER switches; `ollama pull NAME` in another terminal adds one")
            return
        if name.isdigit() and 1 <= int(name) <= len(names):
            name = names[int(name) - 1]
        if name not in names and name + ":latest" in names:
            name += ":latest"
        if name not in names:
            raise Bad(f"{name} is not installed (`ollama pull {name}`)")
        if self.model and name != self.model:
            self.llm.unload(self.model)  # two models at once do not fit a small Mac
        self.model = name
        print(f"model: {name}")

    def scope(self):
        inside = subprocess.run(["git", "rev-parse"], cwd=self.repo.root, capture_output=True).returncode == 0
        return "--untracked" if inside else "--no-index"

    def command(self, line):
        """Runs a /command. False ends the session."""
        cmd, _, arg = line.partition(" ")
        arg = arg.strip()
        if cmd in ("/quit", "/exit", "/bye"):
            return False
        if cmd == "/add":
            for spec in arg.split():
                print("added " + self.repo.add(spec))
        elif cmd == "/drop":
            for name in arg.split() or list(self.repo.files):
                if self.repo.files.pop(self.repo.rel(name), 0) == 0:
                    raise Bad(f"{name} was not added")
        elif cmd == "/files":
            for rel, span in self.repo.files.items():
                print(f"  {rel}{':%d-%d' % span if span else ''}  ~{tokens(self.repo.shown(rel))} tokens")
            print(f"  context: {self.llm.ctx} tokens, {REPLY} kept for the answer")
        elif cmd == "/find" and arg:
            hits = self.grep(arg)
            print("\n".join(h[:160] for h in hits[:30]) or "no match")
            if len(hits) > 30:
                print(f"... {len(hits) - 30} more")
        elif cmd == "/model":
            self.pick(arg)
        elif cmd == "/ask" and arg:
            self.ask(arg)
        elif cmd == "/run" and arg:
            told = self.shell(arg, 3000)
            self.failure = "" if told.startswith("exit code 0\n") else f"\n\n`{arg}` failed: {told}"
        elif cmd == "/undo":
            print("reverted " + ", ".join(self.repo.revert()))
            self.history = []
        elif cmd == "/clear":
            self.history, self.failure = [], ""
        else:
            print(HELP)
        return True

    def loop(self):
        print(f"{self.repo.root}  model: {self.model}  (/help lists commands)")
        while True:
            try:
                line = input("\n> ").strip()
            except (EOFError, KeyboardInterrupt):
                print()
                return
            try:
                if line.startswith("/"):
                    if not self.command(line):
                        return
                elif line.lower() in ("y", "n", "yes", "no"):
                    print("nothing to confirm")
                elif line:
                    self.request(line) if self.repo.files else self.agent(line)
            except (Bad, OSError) as e:
                print(f"error: {e}")
            except (KeyboardInterrupt, EOFError):
                print("\n[stopped]")


def selftest():
    import tempfile

    def bad(f, *a):
        try:
            f(*a)
        except Bad:
            return True
        return False

    block = lambda s, r, f="FILE: a.c\n": f"{f}<<<<<<< SEARCH\n{s}=======\n{r}>>>>>>> REPLACE\n"
    assert parse("Sure:\n**FILE: `a.c`**\n```c\n" + block("x\n", "y\n", "")) == [("a.c", "x\n", "y\n")]
    assert parse("just an answer") == []
    assert bad(parse, block("x\n", "y\n", "")) and bad(parse, "FILE: a.c\n<<<<<<< SEARCH\nx\n")
    assert apply("a\nb\nc\n", "b\n", "B\n") == "a\nB\nc\n"
    assert apply("if:\n    a\n    b\n", "a\nb\n", "a\n  x\nb\n") == "if:\n    a\n      x\n    b\n"
    assert bad(apply, "a\na\n", "a\n", "b\n") and bad(apply, "a\n", "z\n", "b\n") and bad(apply, "a\n", "", "b\n")
    two = "f() {\n  a\n}\n\ng() {\n  b\n}\n"
    assert rewrite(two, "f() {\n  A\n}\n") == two.replace("  a", "  A")  # stops at the right brace
    assert bad(rewrite, two, "h() {\n}\n")
    with tempfile.TemporaryDirectory() as d:
        repo = Repo(d)
        (repo.root / "a.c").write_text("one\ntwo\nthree\n")
        (repo.root / "b.c").write_text("b\n")
        repo.add("a.c:1-2")
        assert "three" not in repo.prompt()
        assert bad(repo.plan, block("b\n", "x\n", "FILE: b.c\n"))  # not added
        assert bad(repo.plan, block("", "x\n", "FILE: ../evil\n")) and bad(repo.plan, block("", "x\n", "FILE: .git/hooks/x\n"))
        assert bad(repo.plan, block("two\n", "2\n") + block("nope\n", "x\n"))  # all blocks or none
        new = repo.plan(block("two\n", "2\n2b\n") + block("", "new\n", "FILE: sub/n.c\n"))
        assert repo.read("a.c") == "one\ntwo\nthree\n"  # planning writes nothing
        assert repo.plan("FILE: a.c (lines 1 to 2 only)\n```c\nONE\ntwo\n```\n") == {"a.c": "ONE\ntwo\nthree\n"}  # range rewritten
        assert repo.plan("FILE: a.c\n<<<<<<< SEARCH\none\n2\nthree\n>>>>>>> REPLACE\n") == {"a.c": "one\n2\nthree\n"}
        assert repo.plan("FILE: a.c\n```\none\ntwo\n```\n") == {}
        repo.commit(new)
        assert repo.read("a.c") == "one\n2\n2b\nthree\n" and repo.read("sub/n.c") == "new\n" and repo.files["a.c"] == (1, 3)
        repo.revert()
        assert repo.read("a.c") == "one\ntwo\nthree\n" and not (repo.root / "sub/n.c").exists()
        repo.commit(repo.plan(block("one\n", "1\n")))
        repo.write("a.c", "mine\n")
        assert bad(repo.revert) and repo.read("a.c") == "mine\n"  # never over a later change
    assert spoken('Sure {x} {"name": "read", "arguments": {"path": "a"}}') == [{"name": "read", "arguments": {"path": "a"}}]
    assert favourite([("z:1b", 1), (BEST[1], 9)]) == BEST[1] and favourite([("a", 2), ("b", 1)]) == "b"
    assert problem("a.py", "def f(:\n") and not problem("a.py", "x = 1\n") and problem("a.json", "{") and not problem("a.md", "{")
    assert problem("a.cpp", "f() {\n  g(1);\n") and not problem("a.cpp", "f() { g('{', \"(\\\"\"); } // }\n/* ( */")
    told = plain([{"role": "system", "content": "S"}, {"role": "assistant", "content": "", "tool_calls": [{"function": {"name": "read", "arguments": {"path": "a"}}}]},
                  {"role": "tool", "tool_name": "read", "content": "R"}], TOOLS)
    assert "create(path, content)" in told[0]["content"] and spoken(told[1]["content"]) and told[2]["role"] == "user"
    with tempfile.TemporaryDirectory() as d:
        repo = Repo(d)
        repo.write("a.c", "f() {\n}\n")
        repo.write("b.c", "f() {\n")
        assert repo.broken({"a.c": "f() \n}\n"}) and not repo.broken({"b.c": "g() {\n"}) and repo.broken({"n.json": "["})
    with tempfile.TemporaryDirectory() as d:
        s = Session(Repo(d), Ollama(8192), "m")
        s.out = lambda t: None
        s.repo.write("a.c", "one\ntwo\nthree\n")
        script = [[("search", {"text": "two"})], [("read", {"path": "../x"})],
                  [("edit", {"path": "a.c", "from_line": 2, "to_line": 2, "change": "c"})], []]

        def chat(model, messages, out, tools=None, calls=None):
            if not tools:
                return block("two\n", "2\n")
            calls += [{"name": n, "arguments": a} for n, a in script.pop(0)]
            asked.append(messages[-1]["content"])
            return "done"

        import builtins
        asked, s.llm.chat, real = [], chat, builtins.input
        builtins.input = lambda *a: "y"
        try:
            s.agent("go")
        finally:
            builtins.input = real
        assert s.place("a.c") == "a.c" and bad(s.place, "zz.c")
        s.repo.write("src/deep/b.py", "x = 1\n\n\ndef area(w):\n    return w\n")
        assert s.place("deep/b.py") == "src/deep/b.py" and s.defined("area") == ("src/deep/b.py", 4) and not s.defined("return")
        assert "4: def area" in s.hints("fix area please") and s.hints("nothing here") == ""
        assert "a.c:2:two" in asked[1] and "outside" in asked[2] and "applied" in asked[3] and not script
        assert s.repo.read("a.c") == "one\n2\nthree\n" and not s.repo.files and s.history[-1]["content"] == "done"
        s.repo.revert()
        assert s.repo.read("a.c") == "one\ntwo\nthree\n"
        s.repo.write("doc.md", "two parts\n")
        assert s.grep("two")[-1].startswith("doc.md") and s.together("TWO one") == ["a.c"]
    print("ok")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("files", nargs="*", metavar="FILE[:FROM-TO]")
    p.add_argument("--model", help="an installed Ollama model (default: the first of " + ", ".join(BEST) + " you have, else the smallest)")
    p.add_argument("--ctx", type=int, default=8192, help="context tokens (default 8192; more needs more memory)")
    p.add_argument("--selftest", action="store_true")
    a = p.parse_args()
    if a.selftest:
        return selftest()
    try:
        import readline  # noqa: F401  line editing and history in input()
    except ImportError:
        pass
    try:
        top = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True)
        root = Path(top.stdout.strip() if top.returncode == 0 else Path.cwd()).resolve()
        if root in (Path.home().resolve(), Path(root.anchor)):
            raise Bad("cd into a project folder first")
        if top.returncode:
            print("warning: no git repository here, so only /undo can revert an edit, and only in this session")
        s = Session(Repo(root), Ollama(a.ctx), None)
        found = s.llm.models()
        if not found:
            raise Bad(f"no models installed (`ollama pull {BEST[0]}`)")
        s.pick(a.model or favourite(found))
        for f in a.files:
            s.repo.add(f)
    except Bad as e:
        sys.exit(f"error: {e}")
    s.loop()


if __name__ == "__main__":
    main()
