"""PreToolUse guard for ObeliskChamber's hard rules (CLAUDE.md section 1), checked in code instead of left to memory.

Blocks (exit 2, reason on stderr, which Claude sees):
- git push with --force, --force-with-lease, -f or a +refspec; pushes to master or main; deleting remote branches
- git commit --amend when HEAD is already on a remote branch (never amend pushed commits)
- git add -f / --force (ignored files here are game files and generated output)
- git commit with staged game data: console file types, romfs/exefs/game folders, extracted guest code, files over 25 MB
- -march=native added to release build files (game-build/release, make-release scripts, game-build/fefw/CMakeLists.txt)
Anything it cannot parse is allowed: the guard never stops work because of its own error.
"""
import json, os, re, subprocess, sys

SEG = r"[^;&|\n]*"  # one command of a chain
GAME_EXT = {".nso", ".nro", ".npdm", ".nca", ".nsp", ".xci", ".nsz", ".xcz", ".keys", ".spv", ".bntx", ".bfres",
            ".bfsar", ".bfstm", ".bwav", ".bars", ".msbt", ".sarc", ".szs", ".zs", ".pack", ".byml", ".bgyml"}
GAME_PATH = re.compile(r"(^|/)(romfs|exefs|game)/|recomp/tests/(guest|cull)_fns\.inc$", re.I)
RELEASE_FILES = re.compile(r"(^|/)(game-build/release/|game-build/scripts/make-release|game-build/fefw/CMakeLists\.txt$)", re.I)
MAX_BYTES = 25 * 1024 * 1024


def block(msg):
    sys.stderr.write("Blocked by .claude/hooks/guard.py (CLAUDE.md section 1): " + msg + "\n")
    sys.exit(2)


def git(*args):
    root = os.environ.get("CLAUDE_PROJECT_DIR") or os.getcwd()
    r = subprocess.run(["git", "-C", root] + list(args), capture_output=True, text=True, timeout=20)
    return r.returncode, r.stdout


def check_command(cmd):
    for m in re.finditer(r"\bgit\b" + SEG + r"\bpush\b" + SEG, cmd):
        push = m.group(0)
        if re.search(r"\s(--force(-with-lease)?(=\S*)?|-f|-[a-zA-Z]*f[a-zA-Z]*)(\s|$)|\s\+\S", push):
            block("force-push is never allowed. Push the branch normally; if it was rejected, fetch and merge instead.")
        if re.search(r"\s(--delete|-d)(\s|$)|\s:\S", push):
            block("deleting remote branches is never allowed.")
        if re.search(r"(?<![\w/.-])(HEAD:)?(refs/heads/)?(master|main)(?![\w/.-])", push):
            block("never push to master or main; push the claude/ branch and open a PR (the owner merges).")
    for m in re.finditer(r"\bgit\b" + SEG + r"\bcommit\b" + SEG, cmd):
        if "--amend" in m.group(0):
            rc, out = git("branch", "-r", "--contains", "HEAD")
            if rc == 0 and out.strip():
                block("HEAD is already pushed (%s); never amend pushed commits. Make a new commit." % out.split()[0])
        rc, out = git("diff", "--cached", "--name-only", "--diff-filter=AM", "-z")
        if rc == 0:
            bad = []
            for f in filter(None, out.split("\0")):
                ext = os.path.splitext(f)[1].lower()
                path = os.path.join(os.environ.get("CLAUDE_PROJECT_DIR") or os.getcwd(), f)
                big = os.path.isfile(path) and os.path.getsize(path) > MAX_BYTES
                if ext in GAME_EXT or GAME_PATH.search(f.replace("\\", "/")) or big:
                    bad.append(f)
            if bad:
                block("staged files look like game data or are over 25 MB: %s. Unstage them (git restore --staged)." % ", ".join(bad[:10]))
    if re.search(r"\bgit\b" + SEG + r"\badd\b" + SEG + r"\s(-f|--force)(\s|$)", cmd):
        block("git add --force would commit an ignored file; ignored files here are game files or generated output. Ask Kai first.")


def check_edit(tool, inp):
    path = (inp.get("file_path") or "").replace("\\", "/")
    if not RELEASE_FILES.search(path):
        return
    if tool == "Write":
        before = ""
        try:
            with open(inp.get("file_path"), encoding="utf-8", errors="replace") as f:
                before = f.read()
        except OSError:
            pass
        added = inp.get("content", "").count("march=native") - before.count("march=native")
    elif tool == "MultiEdit":
        added = sum(e.get("new_string", "").count("march=native") - e.get("old_string", "").count("march=native")
                    for e in inp.get("edits", []))
    else:
        added = inp.get("new_string", "").count("march=native") - inp.get("old_string", "").count("march=native")
    if added > 0:
        block("-march=native must not go into release builds (players' CPUs differ). Keep it to local/PGO builds.")


def main():
    try:
        data = json.load(sys.stdin)
    except Exception:
        return
    tool = data.get("tool_name", "")
    inp = data.get("tool_input") or {}
    try:
        if tool in ("Bash", "PowerShell"):
            check_command(inp.get("command", ""))
        elif tool in ("Edit", "Write", "MultiEdit"):
            check_edit(tool, inp)
    except SystemExit:
        raise
    except Exception as e:  # never block on our own bug
        sys.stderr.write("guard.py error (allowed): %r\n" % e)


if __name__ == "__main__":
    main()
