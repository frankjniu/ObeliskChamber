"""SessionStart context for ObeliskChamber: where this session is, in a few lines, without network calls."""
import os, platform, socket, subprocess

root = os.environ.get("CLAUDE_PROJECT_DIR") or os.getcwd()


def git(*a):
    try:
        r = subprocess.run(["git", "-C", root] + list(a), capture_output=True, text=True, timeout=10)
        return r.stdout.strip() if r.returncode == 0 else ""
    except Exception:
        return ""


lines = []
host = os.environ.get("COMPUTERNAME") or socket.gethostname()
lines.append("Machine: %s (%s). Repo: %s" % (host, platform.system(), root))
branch = git("rev-parse", "--abbrev-ref", "HEAD")
head = git("log", "-1", "--format=%h %cs %s")
lines.append("Branch: %s at %s" % (branch or "?", head or "?"))
counts = git("rev-list", "--left-right", "--count", "origin/master...HEAD")
if counts:
    behind, ahead = counts.split()
    lines.append("Against origin/master as last fetched: %s behind, %s ahead" % (behind, ahead))
dirty = git("status", "--porcelain", "--untracked-files=no")
lines.append("Uncommitted tracked changes: %d files" % (len(dirty.splitlines()) if dirty else 0))
queue = os.path.join(root, "work", "tests", "queue")
if os.path.isdir(queue):
    pending = [f for f in os.listdir(queue) if os.path.isfile(os.path.join(queue, f)) and f != "STOP"]
    stop = os.path.exists(os.path.join(queue, "STOP"))
    lines.append("Test queue (work\\tests\\queue): %d jobs waiting%s" % (len(pending), ", STOP file present" if stop else ""))
print("\n".join(lines))
