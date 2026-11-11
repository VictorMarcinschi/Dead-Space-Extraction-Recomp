# stage_exact.py <base commit> <regex> <file> [<file> ...] [--not <regex>]
# (run with the Python of D:/tools/autoplay-venv from the repository root; then git commit as usual)
# Puts into the index, for each file, the base commit's version plus those hunks of (base -> working tree) whose changed
# lines match the regex, placed by their OLD line numbers (git apply --unidiff-zero places pure insertions by the new
# side's numbers, which are wrong as soon as earlier hunks are left out). Other hunks (other sessions' work in a shared
# checkout) stay out of the index and in the working tree.
import re, subprocess, sys

GIT = r"C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\TeamFoundation\Team Explorer\Git\cmd\git.exe"
args = sys.argv[1:]
never = None
if '--not' in args:
    i = args.index('--not')
    never = re.compile(args[i + 1])
    del args[i:i + 2]
base, want, files = args[0], re.compile(args[1]), args[2:]
def run(a, data=None):
    r = subprocess.run([GIT] + a, input=data, capture_output=True)
    if r.returncode: sys.exit(f"git {' '.join(a)} failed: {r.stderr.decode(errors='replace')}")
    return r.stdout
for path in files:
    old = run(['show', f'{base}:{path}']).split(b'\n')
    diff = run(['diff', '-U0', base, '--', path]).split(b'\n')
    hunks, cur = [], None
    for ln in diff:
        if ln.startswith(b'@@'):
            m = re.match(rb'@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@', ln)
            cur = {'a': int(m.group(1)), 'k': int(m.group(2) if m.group(2) is not None else 1), 'add': [], 'del': []}
            hunks.append(cur)
        elif cur is not None and ln[:1] == b'+': cur['add'].append(ln[1:])
        elif cur is not None and ln[:1] == b'-': cur['del'].append(ln[1:])
    out, pos = [], 1  # pos: next old line (1-based) not yet copied
    taken = left = 0
    for h in hunks:
        body = b'\n'.join(h['add'] + h['del']).decode('utf-8', errors='replace')
        ok = bool(want.search(body)) and not (never and never.search(body))
        first = (h['add'] or h['del'])[0].decode('utf-8', errors='replace').strip()[:100]
        print(f"{'TAKE' if ok else 'left'} {path} old {h['a']},{h['k']}: {first}")
        if not ok:
            left += 1
            continue
        taken += 1
        start = h['a'] if h['k'] else h['a'] + 1  # (a pure insertion goes after old line a)
        out += old[pos - 1:start - 1]
        assert old[start - 1:start - 1 + h['k']] == h['del'], (path, h['a'])
        out += h['add']
        pos = start + h['k']
    out += old[pos - 1:]
    blob = run(['hash-object', '-w', '--stdin'], b'\n'.join(out)).decode().strip()
    run(['update-index', '--cacheinfo', f'100644,{blob},{path}'])
    print(f'  {path}: {taken} hunks in the index, {left} left out')
