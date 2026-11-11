"""Bug-report queue: one Markdown file per finding in gamedata\\autoplay\\reports (git-ignored),
plus index.jsonl. Claude reads the queue, replays the captures and decides what is real; the
reports are leads, deduplicated by kind and key so a run does not file the same thing 100 times.
"""
import json
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
QUEUE = ROOT / "gamedata" / "autoplay" / "reports"


class Reports:
    def __init__(self, run: str, limit: int = 40, level: str = ""):
        self.run = run
        self.level = level
        self.limit = limit
        self.seen: set[tuple[str, str]] = set()
        self.filed: list[Path] = []
        QUEUE.mkdir(parents=True, exist_ok=True)

    def would_file(self, kind: str, key: str) -> bool:
        return (kind, key) not in self.seen and len(self.filed) < self.limit

    def filed_in_level(self, kind: str, key: str) -> bool:
        """An earlier run already reported this kind and key at the same level (known renderer gaps such as
        render_skip 'shadow texture without a depth surface': one report a level, main session)."""
        if not self.level or not (QUEUE / "index.jsonl").exists():
            return False
        for line in open(QUEUE / "index.jsonl", encoding="utf-8"):
            try:
                r = json.loads(line)
            except ValueError:
                continue
            if r.get("kind") != kind or r.get("key") != key:
                continue
            level = r.get("level")
            if level is None:  # (rows from before the level field: the run's own run.json)
                try:
                    level = json.loads((QUEUE.parent / r["run"] / "run.json").read_text(encoding="utf-8"))["args"].get("level")
                except (OSError, ValueError, KeyError):
                    level = None
            if level == self.level:
                return True
        return False

    def file(self, kind: str, key: str, title: str, details: str, screenshot: Path | None = None,
             capture_dir: Path | None = None, events: list[dict] | None = None, log_tail: str = "",
             verdict: dict | None = None) -> Path | None:
        if (kind, key) in self.seen or len(self.filed) >= self.limit:
            return None
        self.seen.add((kind, key))
        stamp = time.strftime("%Y%m%d-%H%M%S")
        path = QUEUE / f"{stamp}_{self.run}_{kind}.md"
        lines = [f"# {title}", "", f"- run: `{self.run}`", f"- kind: `{kind}`", f"- key: `{key}`",
                 f"- filed: {time.strftime('%Y-%m-%d %H:%M:%S')}", f"- status: new", ""]
        lines += [details, ""]
        if screenshot:
            lines.append(f"Screenshot: `{screenshot}`")
        if capture_dir:
            lines.append(f"Captures (if the runtime took one): `{capture_dir}`")
        if verdict:
            lines += ["", "Observer verdict:", "```json", json.dumps(verdict, indent=1), "```"]
        if events:
            lines += ["", "Events around it:", "```"] + [json.dumps(e) for e in events[-20:]] + ["```"]
        if log_tail:
            lines += ["", "Log tail:", "```", log_tail, "```"]
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        with open(QUEUE / "index.jsonl", "a", encoding="utf-8") as f:
            f.write(json.dumps({"file": path.name, "run": self.run, "level": self.level, "kind": kind, "key": key,
                                "title": title, "status": "new"}) + "\n")
        self.filed.append(path)
        return path
