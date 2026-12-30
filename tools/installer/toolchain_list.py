"""Writes launcher/toolchain.txt: the files of Microsoft's C++ compiler and Windows SDK that the set-up fetches when a PC has
no Visual Studio (launcher/toolchain.ps1).

  python -I tools/installer/toolchain_list.py

Nothing is downloaded but the package index and the tables of contents: a .vsix or .nupkg is a zip, and Microsoft's servers
hand out parts of it. Each file's SHA-256 is taken from the same file of the Visual Studio and Windows SDK installed here;
the script stops when one is missing or its size or CRC-32 differs from the package's. Run it again after updating Visual
Studio, then build with the new list.
"""
import concurrent.futures
import hashlib
import json
import pathlib
import re
import struct
import subprocess
import sys
import urllib.request
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
SDK = '10.0.26100'
CHANNEL = 'https://aka.ms/vs/stable/channel'
NUGET = 'https://api.nuget.org/v3-flatcontainer/{0}/{1}/{0}.{1}.nupkg'
# what the programs link: CMakeLists.txt, the #pragma comment(lib) lines, CMake's standard libraries
LIBS = ('kernel32 user32 gdi32 winspool shell32 ole32 oleaut32 uuid comdlg32 advapi32 bcrypt comctl32 d2d1 d3d12 dbghelp dinput8 '
        'dwrite dxgi dxguid imm32 mfplat mfuuid setupapi version windowscodecs winmm wmcodecdspuuid').split()


def get(url, part=None):
    q = urllib.request.Request(url, headers={'Range': f'bytes={part}'} if part else {})
    with urllib.request.urlopen(q, timeout=60) as r:
        if part and r.status != 206:
            sys.exit(f'{url}: the server does not hand out parts')
        return r.read(), r.headers.get('Content-Range', '')


def contents(url):
    """The zip's size and its entries: name, offset of the local header, bytes to the next one, sizes, method, CRC-32."""
    size = int(get(url, '0-0')[1].split('/')[1])
    tail = get(url, f'{max(0, size - 66000)}-{size - 1}')[0]
    n, length, start = struct.unpack('<HII', tail[tail.rfind(b'PK\5\6') + 10:][:10])
    if start == 0xFFFFFFFF or n == 0xFFFF:
        sys.exit(f'{url}: zip64 is not supported')
    d, _ = get(url, f'{start}-{start + length - 1}')
    out, o = [], 0
    while d[o:o + 4] == b'PK\1\2':
        method, = struct.unpack_from('<H', d, o + 10)
        crc, packed, full, name, extra, comment = struct.unpack_from('<IIIHHH', d, o + 16)
        at, = struct.unpack_from('<I', d, o + 42)
        out.append({'name': d[o + 46:o + 46 + name].decode(), 'at': at, 'packed': packed, 'size': full, 'method': method, 'crc': crc})
        o += 46 + name + extra + comment
    if len(out) != n:
        sys.exit(f'{url}: unreadable table of contents')
    ends = sorted(e['at'] for e in out) + [start]
    after = dict(zip(ends, ends[1:]))
    for e in out:
        e['span'] = after[e['at']] - e['at']
    return size, out


def main():
    where = pathlib.Path(r'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe')
    vs = pathlib.Path(subprocess.check_output([where, '-latest', '-products', '*', '-property', 'installationPath'], text=True).strip())
    kit = pathlib.Path(r'C:\Program Files (x86)\Windows Kits\10')
    msvc = sorted((vs / 'VC/Tools/MSVC').iterdir())[-1].name  # 14.51.36231
    vc = 'Microsoft.VC.' + '.'.join(msvc.split('.')[:2])
    llvm, cmake = 'Contents/VC/Tools/Llvm/x64/', 'Contents/Common7/IDE/CommonExtensions/Microsoft/CMake/'
    crt = f'Contents/VC/Tools/MSVC/{msvc}/'
    libs = '|'.join(LIBS)
    # package -> [pattern of the names in it, folder of the tools it goes to]; group 1 is the path below that folder
    picks = {
        'Microsoft.VisualStudio.VC.Llvm.Clang': [(llvm + r'(bin/(?:clang-cl|lld-link|llvm-lib|llvm-rc|llvm-mt)\.exe)', ''),
                                                 (llvm + r'(lib/clang/\d+/include/.+)', '')],
        'Microsoft.VisualStudio.VC.CMake': [(cmake + r'CMake/(bin/(?:cmake|cmcldeps)\.exe|share/cmake-[\d.]+/(?:Modules|Templates)/.+)', 'cmake/'),
                                            (cmake + r'Ninja/(ninja\.exe)', 'bin/')],
        vc + '.CRT.Headers.base': [(crt + r'(include/.+)', 'crt/')],
        vc + '.CRT.x64.Desktop.base': [(crt + r'lib/x64/((?:libcmt|libcpmt|libvcruntime)\.lib)', 'crt/lib/')],
        vc + '.CRT.x64.Store.base': [(crt + r'lib/x64/(oldnames\.lib)', 'crt/lib/')],
        'microsoft.windows.sdk.cpp': [(rf'c/Include/{SDK}\.0/((?:ucrt|um|shared|winrt)/.+)', 'sdk/include/')],
        'microsoft.windows.sdk.cpp.x64': [(rf'c/(ucrt/x64/libucrt\.lib|um/x64/(?:{libs})\.lib)', 'sdk/lib/')],
    }
    channel = json.loads(get(CHANNEL)[0].decode('utf-8-sig'))
    index = json.loads(get(next(i for i in channel['channelItems'] if i['type'] == 'Manifest')['payloads'][0]['url'])[0].decode('utf-8-sig'))
    urls = {p['id']: p['payloads'][0]['url'] for p in index['packages']
            if p['id'] in picks and p.get('productArch') in (None, 'neutral', 'x64')}
    for p in picks:
        if p.startswith('microsoft.windows.sdk'):
            versions = [v for v in json.loads(get(f'https://api.nuget.org/v3-flatcontainer/{p}/index.json')[0])['versions']
                        if v.startswith(SDK + '.') and '-' not in v]
            urls[p] = NUGET.format(p, max(versions, key=lambda v: int(v.split('.')[3])))
    if missing := picks.keys() - urls.keys():
        sys.exit(f'not in the index of Visual Studio: {", ".join(sorted(missing))}. Update the Visual Studio of this PC first.')
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        tables = dict(zip(picks, pool.map(lambda p: contents(urls[p]), picks)))

    def installed(name):
        if name.startswith('Contents/'):
            return vs / name[9:]
        return kit / name[2:] if name.startswith('c/Include/') else kit / f'Lib/{SDK}.0' / name[2:]

    def line(e, to):
        path = installed(e['name'])
        data = path.read_bytes() if path.is_file() else b''
        if len(data) != e['size'] or zlib.crc32(data) != e['crc']:
            sys.exit(f'{path} is not the file of the package ({e["name"]}). Update Visual Studio and its Windows SDK first.')
        if e['method'] not in (0, 8):
            sys.exit(f'{e["name"]}: compression method {e["method"]}')
        return '\t'.join(map(str, (e['at'], e['span'], e['packed'], e['size'], e['method'], hashlib.sha256(data).hexdigest(), to)))

    # the version clang-cl reports when it finds cl.exe; without Visual Studio it has to be told
    cl = subprocess.run([vs / f'VC/Tools/MSVC/{msvc}/bin/Hostx64/x64/cl.exe'], capture_output=True, text=True).stderr
    out = ['# Written by tools/installer/toolchain_list.py. package: name, size, address; below it its files: offset, length with',
           '# header, packed size, size, method, SHA-256, path.', 'msc-version\t' + re.search(r'\d+\.\d+\.\d+', cl)[0]]
    count = total = 0
    for p, rules in picks.items():
        size, entries = tables[p]
        out.append(f'package\t{p}\t{size}\t{urls[p]}')
        found = 0
        for e in sorted(entries, key=lambda e: e['at']):
            for pattern, to in rules:
                if (m := re.fullmatch(pattern, e['name'], re.I)) and '%' not in m[1]:
                    out.append(line(e, to + m[1]))
                    found, total = found + 1, total + e['span']
        if not found:
            sys.exit(f'{p}: nothing in it matches')
        count += found
    (ROOT / 'launcher/toolchain.txt').write_text('\n'.join(out) + '\n', encoding='utf-8', newline='\n')
    print(f'launcher/toolchain.txt: {count} files, {total / 1e6:.0f} MB to download')


main()
