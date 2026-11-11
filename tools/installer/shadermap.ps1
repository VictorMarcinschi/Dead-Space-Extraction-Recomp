<#
Shader map (docs/PACKAGING.md "Shader map", owner 2026-11-03): the setup fills a fresh install's pipeline
inventory (<user>\shadercache\pipelines.bin, rsx_d3d12.cpp namespace inventory) from the user's own disc,
so that the startup precompile compiles every shader and pipeline state before the first play.

The map (tools\installer\shadermap_BCES00078.smap) holds no game bytes: per vertex / fragment program
its inventory key, our own draw-state description (PsVariant), the place on the disc (EBOOT.elf, or a
psarc entry, + offset + length) and a hash; per pipeline state its key, the two program keys and our
D3D12 pipeline description (no shader code). Heavenly Sword's programs are in EBOOT.elf (1), the SpeedTree
shader objects HS/content_ps3/cg/rsx/*.sho (29) and global.wad's zlib entries (445; 2026-11-06, all of the
owner's and the bot's inventories).

  build (developers, from inventories recorded while playing, and the owner's game folder):
    powershell -File tools\installer\shadermap.ps1 build -Inventory userdata\shadercache\pipelines.bin[,more]
        -Game gamedata\BCES00078 -Map tools\installer\shadermap_BCES00078.smap
  apply (the setup):
    powershell -File tools\installer\shadermap.ps1 apply -Map tools\installer\shadermap_BCES00078.smap
        -Game <game folder> -Out <user>\shadercache\pipelines.bin
    An existing inventory is kept and only gains the records it lacks.

Fragment programs carry inline constants that the game patches while running: they are located and
hashed with those 16-byte slots left out (the shader the renderer generates does not depend on them;
the constants reach it in a constant buffer).
#>
param([Parameter(Mandatory)][ValidateSet('build', 'apply')][string]$Mode, [string[]]$Inventory = @(), [Parameter(Mandatory)][string]$Game,
      [Parameter(Mandatory)][string]$Map, [string]$Out = '')
$ErrorActionPreference = 'Stop'
$Inventory = @(($Inventory -join ',') -split '[,;]' | Where-Object { $_ } | ForEach-Object { (Resolve-Path $_).Path })
$Game = (Resolve-Path $Game).Path

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Text;

public static class ShaderMap {
    // --- inventory (rsx_d3d12.cpp namespace inventory) -------------------------------------------
    const string kInvMagic = "RFOMINV1";
    public class Vs { public ulong key; public uint start; public long bits; public byte[] be; public int src = -1; public long off; public ulong hash; }
    public class Ps { public ulong key, fpKey; public byte[] variant; public byte[] code; public int src = -1; public long off; public ulong hash; }
    public class Pso { public ulong key, vsKey, psKey; public byte[] desc; }
    public static uint Check;  // sizeof(PsVariant) << 16 | sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC)
    public static List<Vs> V = new List<Vs>();
    public static List<Ps> P = new List<Ps>();
    public static List<Pso> S = new List<Pso>();
    public static List<string> Sources = new List<string>();
    static HashSet<ulong> have = new HashSet<ulong>();

    public static void ReadInventory(string path) {
        byte[] d = File.ReadAllBytes(path);
        if (d.Length < 12 || Encoding.ASCII.GetString(d, 0, 8) != kInvMagic) throw new Exception(path + ": not a pipeline inventory");
        uint check = BitConverter.ToUInt32(d, 8);
        if (Check == 0) Check = check;
        else if (check != Check) throw new Exception(path + ": another inventory layout");
        int psVariant = (int)(check >> 16);
        int at = 12;
        while (at + 13 <= d.Length) {
            byte kind = d[at]; ulong key = BitConverter.ToUInt64(d, at + 1); int len = BitConverter.ToInt32(d, at + 9);
            int b = at + 13;
            if (len < 0 || b + len > d.Length) break;
            if (have.Add(key)) {
                if (kind == (byte)'V' && len >= 12 && (len - 12) % 16 == 0) {
                    Vs r = new Vs(); r.key = key; r.start = BitConverter.ToUInt32(d, b); r.bits = BitConverter.ToInt64(d, b + 4);
                    int n = (len - 12) / 4; r.be = new byte[n * 4];
                    for (int i = 0; i < n; i++) { uint w = BitConverter.ToUInt32(d, b + 12 + 4 * i); r.be[4 * i] = (byte)(w >> 24); r.be[4 * i + 1] = (byte)(w >> 16); r.be[4 * i + 2] = (byte)(w >> 8); r.be[4 * i + 3] = (byte)w; }
                    V.Add(r);
                } else if (kind == (byte)'P' && len > 8 + psVariant) {
                    Ps r = new Ps(); r.key = key; r.fpKey = BitConverter.ToUInt64(d, b);
                    r.variant = Sub(d, b + 8, psVariant); r.code = Sub(d, b + 8 + psVariant, len - 8 - psVariant);
                    P.Add(r);
                } else if (kind == (byte)'S' && len >= 16) {
                    Pso r = new Pso(); r.key = key; r.vsKey = BitConverter.ToUInt64(d, b); r.psKey = BitConverter.ToUInt64(d, b + 8); r.desc = Sub(d, b + 16, len - 16);
                    S.Add(r);
                } else have.Remove(key);
            }
            at = b + len;
        }
    }
    static byte[] Sub(byte[] d, int o, int n) { byte[] r = new byte[n]; Buffer.BlockCopy(d, o, r, 0, n); return r; }

    // fragment programs: 16-byte instructions, a constant (16 bytes) after an instruction with a
    // constant operand (a source word's type bits == 2, words halfword-swapped in memory)
    public static bool[] ConstSlots(byte[] code) {
        bool[] m = new bool[code.Length];
        for (int pos = 0; pos + 16 <= code.Length; ) {
            bool c = false;
            for (int k = 1; k <= 3; k++) { uint y = BE32(code, pos + 4 * k); if ((((y >> 16) | (y << 16)) & 3) == 2) c = true; }
            pos += 16;
            if (c) { for (int i = pos; i < pos + 16 && i < code.Length; i++) m[i] = true; pos += 16; }
        }
        return m;
    }
    static uint BE32(byte[] b, int o) { return (uint)(b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]); }
    public static ulong Fnv(byte[] b, int o, int n, bool[] skip) {
        ulong h = 0xcbf29ce484222325UL;
        for (int i = 0; i < n; i++) { byte x = skip != null && skip[i] ? (byte)0 : b[o + i]; h ^= x; h *= 0x100000001b3UL; }
        return h;
    }

    // --- psarc ------------------------------------------------------------------------------------
    public class Psarc {
        FileStream f; byte[] toc; int entrySize, entries, blockSize, bytesPer, sizesAt;
        public string[] Names;
        public Psarc(string path) {
            f = File.OpenRead(path);
            byte[] h = new byte[32]; f.Read(h, 0, 32);
            if (BE32(h, 0) != 0x50534152) throw new Exception(path + ": not a psarc");
            int tocLength = (int)BE32(h, 12); entrySize = (int)BE32(h, 16); entries = (int)BE32(h, 20); blockSize = (int)BE32(h, 24);
            toc = new byte[tocLength - 32]; f.Read(toc, 0, toc.Length);
            bytesPer = blockSize <= 0x10000 ? 2 : blockSize <= 0x1000000 ? 3 : 4;
            sizesAt = entries * entrySize;
            Names = Encoding.UTF8.GetString(Entry(0)).Split('\n');
        }
        public int Count { get { return Math.Min(Names.Length, entries - 1); } }
        public byte[] Entry(int i) {  // (entry 0 = the manifest; file k = entry k + 1)
            int e = i * entrySize;
            int bi = (int)BE32(toc, e + 16);
            long size = ((long)toc[e + 20] << 32) | BE32(toc, e + 21);
            long pos = ((long)toc[e + 25] << 32) | BE32(toc, e + 26);
            MemoryStream o = new MemoryStream((int)Math.Min(size, 1 << 30));
            byte[] buf = new byte[blockSize];
            while (o.Length < size) {
                int at = sizesAt + bi * bytesPer, bs = 0;
                for (int k = 0; k < bytesPer; k++) bs = (bs << 8) | toc[at + k];
                if (bs == 0) bs = blockSize;
                byte[] b = new byte[bs];
                f.Position = pos; int got = 0; while (got < bs) { int n = f.Read(b, got, bs - got); if (n <= 0) break; got += n; }
                pos += bs; bi++;
                if (bs == blockSize || b[0] != 0x78) { o.Write(b, 0, (int)Math.Min(bs, size - o.Length)); continue; }
                using (DeflateStream z = new DeflateStream(new MemoryStream(b, 2, bs - 2), CompressionMode.Decompress)) {
                    int n; while ((n = z.Read(buf, 0, buf.Length)) > 0) o.Write(buf, 0, n);
                }
            }
            return o.ToArray();
        }
        public void Close() { f.Close(); }
    }

    // --- Ninja Theory .wad (Heavenly Sword) -------------------------------------------------------
    // "0DAW", u16 version, u16, u32 entry count, u32 data start (= 0x30 + count * 16), 20 bytes, 0xAB
    // padding; then per entry (sorted by hash): u32 offset from the data start, u32 stored size, u32
    // size, u32 name hash. Entries are zlib streams (78 9C), or stored as they are.
    public class Wad {
        FileStream f; byte[] toc; int entries; long dataAt;
        public Wad(string path) {
            f = File.OpenRead(path);
            byte[] h = new byte[16]; f.Read(h, 0, 16);
            if (BE32(h, 0) != 0x30444157) throw new Exception(path + ": not a wad");
            entries = (int)BE32(h, 8); dataAt = BE32(h, 12);
            toc = new byte[entries * 16]; f.Position = 0x30; f.Read(toc, 0, toc.Length);
        }
        public int Count { get { return entries; } }
        public uint Hash(int i) { return BE32(toc, i * 16 + 12); }
        public int Find(uint hash) { for (int i = 0; i < entries; i++) if (Hash(i) == hash) return i; return -1; }
        public byte[] Entry(int i) {
            int e = i * 16;
            long off = BE32(toc, e), stored = BE32(toc, e + 4), size = BE32(toc, e + 8);
            byte[] b = new byte[stored];
            f.Position = dataAt + off; int got = 0; while (got < stored) { int n = f.Read(b, got, (int)stored - got); if (n <= 0) break; got += n; }
            if (stored < 2 || b[0] != 0x78 || stored == size) return b;
            MemoryStream o = new MemoryStream((int)size);
            using (DeflateStream z = new DeflateStream(new MemoryStream(b, 2, (int)stored - 2), CompressionMode.Decompress)) z.CopyTo(o);
            return o.ToArray();
        }
        public void Close() { f.Close(); }
    }

    // --- build: locate every program ----------------------------------------------------------------
    static Dictionary<ulong, List<object>> probe;
    static ulong P16(byte[] b, int o) {
        ulong a = BitConverter.ToUInt64(b, o), c = BitConverter.ToUInt64(b, o + 8);
        return a * 0x9E3779B97F4A7C15UL ^ ((c << 31) | (c >> 33)) * 0xC2B2AE3D27D4EB4FUL;
    }
    public static int Missing() { int n = 0; foreach (Vs v in V) if (v.src < 0) n++; foreach (Ps p in P) if (p.src < 0) n++; return n; }
    public static void Index() {
        probe = new Dictionary<ulong, List<object>>();
        foreach (Vs v in V) if (v.be.Length >= 16) Add(P16(v.be, 0), v);
        foreach (Ps p in P) if (p.code.Length >= 16) Add(P16(p.code, 0), p);
    }
    static void Add(ulong h, object o) { List<object> l; if (!probe.TryGetValue(h, out l)) probe[h] = l = new List<object>(); l.Add(o); }
    public static void Scan(string source, byte[] buf) {
        int src = -1;
        for (int o = 0; o + 16 <= buf.Length; o += 4) {
            List<object> c;
            if (!probe.TryGetValue(P16(buf, o), out c)) continue;
            foreach (object x in c) {
                Vs v = x as Vs; Ps p = x as Ps;
                byte[] want = v != null ? v.be : p.code;
                if ((v != null ? v.src : p.src) >= 0 || o + want.Length > buf.Length) continue;
                bool[] skip = p != null ? ConstSlots(p.code) : null;
                bool ok = true;
                for (int i = 0; i < want.Length && ok; i++) if (buf[o + i] != want[i] && (skip == null || !skip[i])) ok = false;
                if (!ok) continue;
                if (src < 0) { src = Sources.IndexOf(source); if (src < 0) { Sources.Add(source); src = Sources.Count - 1; } }
                if (v != null) { v.src = src; v.off = o; v.hash = Fnv(buf, o, want.Length, null); }
                else { p.src = src; p.off = o; p.hash = Fnv(buf, o, want.Length, skip); }
            }
        }
    }

    // --- the map file --------------------------------------------------------------------------------
    const string kMapMagic = "RFOMSMP1";
    static void AddWindow(HashSet<string> s, byte[] b, int o) {
        int nz = 0; for (int i = 0; i < 16; i++) if (b[o + i] != 0) nz++;
        if (nz >= 4) s.Add(Convert.ToBase64String(b, o, 16));
    }
    public static void WriteMap(string path) {
        MemoryStream ms = new MemoryStream();
        BinaryWriter w = new BinaryWriter(ms);
        w.Write(Check);
        w.Write(Sources.Count); foreach (string s in Sources) w.Write(s);
        int nv = 0, np = 0; foreach (Vs v in V) if (v.src >= 0) nv++; foreach (Ps p in P) if (p.src >= 0) np++;
        w.Write(nv); foreach (Vs v in V) if (v.src >= 0) { w.Write(v.key); w.Write(v.start); w.Write(v.bits); w.Write(v.src); w.Write(v.off); w.Write(v.be.Length); w.Write(v.hash); }
        w.Write(np); foreach (Ps p in P) if (p.src >= 0) { w.Write(p.key); w.Write(p.fpKey); w.Write(p.variant.Length); w.Write(p.variant); w.Write(p.src); w.Write(p.off); w.Write(p.code.Length); w.Write(p.hash); }
        HashSet<ulong> ok = new HashSet<ulong>(); foreach (Vs v in V) if (v.src >= 0) ok.Add(v.key); foreach (Ps p in P) if (p.src >= 0) ok.Add(p.key);
        List<Pso> keep = new List<Pso>(); foreach (Pso s in S) if (ok.Contains(s.vsKey) && ok.Contains(s.psKey)) keep.Add(s);
        w.Write(keep.Count); foreach (Pso s in keep) { w.Write(s.key); w.Write(s.vsKey); w.Write(s.psKey); w.Write(s.desc.Length); w.Write(s.desc); }
        w.Flush();
        // the map must hold no game bytes: no 16-byte window of any program (as recorded, or as the
        // disc's big-endian vertex program words) with 4 or more non-zero bytes may occur in it (2026-11-04:
        // the only matches were windows with one 0x40 byte among zeros, from our own structures)
        HashSet<string> windows = new HashSet<string>();
        foreach (Vs v in V) for (int o = 0; o + 16 <= v.be.Length; o += 4) { AddWindow(windows, v.be, o); byte[] le = new byte[16]; for (int i = 0; i < 16; i += 4) { le[i] = v.be[o + i + 3]; le[i + 1] = v.be[o + i + 2]; le[i + 2] = v.be[o + i + 1]; le[i + 3] = v.be[o + i]; } AddWindow(windows, le, 0); }
        foreach (Ps p in P) for (int o = 0; o + 16 <= p.code.Length; o += 4) AddWindow(windows, p.code, o);
        byte[] mb = ms.ToArray();
        for (int o = 0; o + 16 <= mb.Length; o++)
            if (windows.Contains(Convert.ToBase64String(mb, o, 16))) throw new Exception("the map would contain shader program bytes (offset " + o + "): not written");
        using (FileStream f = File.Create(path)) {
            byte[] m = Encoding.ASCII.GetBytes(kMapMagic); f.Write(m, 0, m.Length);
            using (DeflateStream z = new DeflateStream(f, CompressionLevel.Optimal)) { byte[] b = ms.ToArray(); z.Write(b, 0, b.Length); }
        }
        Console.WriteLine(string.Format("map: {0} vertex programs, {1} fragment program variants, {2} pipeline states ({3} without both programs left out), {4} sources",
            nv, np, keep.Count, S.Count - keep.Count, Sources.Count));
    }

    // --- apply: rebuild the inventory from the user's disc ------------------------------------------
    public static string Apply(string mapPath, string game, string outPath) {
        byte[] all = File.ReadAllBytes(mapPath);
        if (Encoding.ASCII.GetString(all, 0, 8) != kMapMagic) throw new Exception(mapPath + ": not a shader map");
        MemoryStream body = new MemoryStream();
        using (DeflateStream z = new DeflateStream(new MemoryStream(all, 8, all.Length - 8), CompressionMode.Decompress)) z.CopyTo(body);
        body.Position = 0;
        BinaryReader r = new BinaryReader(body);
        uint check = r.ReadUInt32();
        int ns = r.ReadInt32(); string[] src = new string[ns]; for (int i = 0; i < ns; i++) src[i] = r.ReadString();
        // the sources: a plain file under the game folder, "<psarc>|<entry name>", or "<wad>|#<entry hash>"
        byte[][] data = new byte[ns][];
        Dictionary<string, Psarc> arcs = new Dictionary<string, Psarc>();
        Dictionary<string, Wad> wads = new Dictionary<string, Wad>();
        for (int i = 0; i < ns; i++) {
            string[] parts = src[i].Split('|');
            string file = Path.Combine(game, parts[0].Replace('/', '\\'));
            if (parts.Length == 1) { data[i] = File.ReadAllBytes(file); continue; }
            if (parts[1].StartsWith("#")) {
                Wad wd; if (!wads.TryGetValue(file, out wd)) wads[file] = wd = new Wad(file);
                int k = wd.Find(Convert.ToUInt32(parts[1].Substring(1), 16));
                if (k < 0) throw new Exception(parts[1] + " not in " + file);
                data[i] = wd.Entry(k);
                continue;
            }
            Psarc a; if (!arcs.TryGetValue(file, out a)) arcs[file] = a = new Psarc(file);
            int k2 = Array.IndexOf(a.Names, parts[1]);
            if (k2 < 0 || k2 >= a.Count) throw new Exception(parts[1] + " not in " + file);
            data[i] = a.Entry(k2 + 1);
        }
        foreach (Psarc a in arcs.Values) a.Close();
        foreach (Wad wd in wads.Values) wd.Close();
        // the user's inventory: kept, records only added
        HashSet<ulong> exist = new HashSet<ulong>();
        bool fresh = !File.Exists(outPath);
        if (!fresh) {
            byte[] d = File.ReadAllBytes(outPath);
            if (d.Length < 12 || Encoding.ASCII.GetString(d, 0, 8) != kInvMagic || BitConverter.ToUInt32(d, 8) != check) fresh = true;  // another layout: the game sets it aside anyway
            else for (int at = 12; at + 13 <= d.Length; ) { int len = BitConverter.ToInt32(d, at + 9); if (len < 0 || at + 13 + len > d.Length) break; exist.Add(BitConverter.ToUInt64(d, at + 1)); at += 13 + len; }
        }
        MemoryStream o = new MemoryStream();
        BinaryWriter w = new BinaryWriter(o);
        if (fresh) { w.Write(Encoding.ASCII.GetBytes(kInvMagic)); w.Write(check); }
        int added = 0, bad = 0;
        int nv = r.ReadInt32();
        for (int i = 0; i < nv; i++) {
            ulong key = r.ReadUInt64(); uint start = r.ReadUInt32(); long bits = r.ReadInt64(); int s = r.ReadInt32(); long off = r.ReadInt64(); int len = r.ReadInt32(); ulong h = r.ReadUInt64();
            byte[] b = data[s];
            if (off + len > b.Length || Fnv(b, (int)off, len, null) != h) { bad++; continue; }
            if (exist.Contains(key)) continue;
            w.Write((byte)'V'); w.Write(key); w.Write(12 + len); w.Write(start); w.Write(bits);
            for (int k = 0; k < len; k += 4) w.Write(BE32(b, (int)off + k));  // (words in host order, as recorded)
            added++;
        }
        int np = r.ReadInt32();
        for (int i = 0; i < np; i++) {
            ulong key = r.ReadUInt64(); ulong fpKey = r.ReadUInt64(); int vl = r.ReadInt32(); byte[] variant = r.ReadBytes(vl);
            int s = r.ReadInt32(); long off = r.ReadInt64(); int len = r.ReadInt32(); ulong h = r.ReadUInt64();
            byte[] b = data[s];
            if (off + len > b.Length) { bad++; continue; }
            byte[] code = Sub(b, (int)off, len);
            if (Fnv(code, 0, len, ConstSlots(code)) != h) { bad++; continue; }
            if (exist.Contains(key)) continue;
            w.Write((byte)'P'); w.Write(key); w.Write(8 + vl + len); w.Write(fpKey); w.Write(variant); w.Write(code);
            added++;
        }
        int nso = r.ReadInt32();
        for (int i = 0; i < nso; i++) {
            ulong key = r.ReadUInt64(); ulong vk = r.ReadUInt64(); ulong pk = r.ReadUInt64(); int dl = r.ReadInt32(); byte[] desc = r.ReadBytes(dl);
            if (exist.Contains(key)) continue;
            w.Write((byte)'S'); w.Write(key); w.Write(16 + dl); w.Write(vk); w.Write(pk); w.Write(desc);
            added++;
        }
        w.Flush();
        Directory.CreateDirectory(Path.GetDirectoryName(outPath));
        using (FileStream f = new FileStream(outPath, fresh ? FileMode.Create : FileMode.Append)) { byte[] x = o.ToArray(); f.Write(x, 0, x.Length); }
        return string.Format("{0} vertex programs, {1} fragment program variants, {2} pipeline states in the map; {3} records added to {4}{5}",
            nv, np, nso, added, outPath, bad > 0 ? string.Format(" ({0} programs did not match your disc and were left out)", bad) : "");
    }
}
'@

if ($Mode -eq 'build') {
    if (-not $Inventory.Count) { throw '-Inventory <pipelines.bin>[,more] is needed for build' }
    foreach ($i in $Inventory) { [ShaderMap]::ReadInventory($i) }
    Write-Host ("inventories: {0} vertex programs, {1} fragment program variants, {2} pipeline states (union)" -f [ShaderMap]::V.Count, [ShaderMap]::P.Count, [ShaderMap]::S.Count)
    [ShaderMap]::Index()
    $usr = Join-Path $Game 'PS3_GAME\USRDIR'
    [ShaderMap]::Scan('PS3_GAME/USRDIR/EBOOT.elf', [IO.File]::ReadAllBytes((Join-Path $usr 'EBOOT.elf')))
    Write-Host "after EBOOT.elf: $([ShaderMap]::Missing()) program(s) still to find"
    # Heavenly Sword: the SpeedTree / SpeedGrass shader objects (HS/content_ps3/cg/rsx/*.sho, plain
    # files, offsets into the file), then the entries of the .wad archives (zlib per entry: global.wad,
    # then the levels' wads; the audio wads hold none), as "<wad>|#<entry hash>" sources.
    # (R3's psarc entries, "<psarc>|<entry>", are still understood by apply.)
    foreach ($f in @(Get-ChildItem (Join-Path $usr 'HS\content_ps3\cg\rsx') -Filter *.sho -ErrorAction SilentlyContinue)) {
        if ([ShaderMap]::Missing() -eq 0) { break }
        [ShaderMap]::Scan($f.FullName.Substring($Game.Length + 1).Replace('\', '/'), [IO.File]::ReadAllBytes($f.FullName))
    }
    Write-Host "after the .sho files: $([ShaderMap]::Missing()) program(s) still to find"
    $wads = @(Get-ChildItem (Join-Path $usr 'HS\global_wads') -Filter *.wad -ErrorAction SilentlyContinue) +
            @(Get-ChildItem (Join-Path $usr 'HS\content_neutral\levels') -Recurse -Filter *.wad -ErrorAction SilentlyContinue | Sort-Object FullName)
    foreach ($f in $wads) {
        if ([ShaderMap]::Missing() -eq 0) { break }
        $rel = $f.FullName.Substring($Game.Length + 1).Replace('\', '/')
        $before = [ShaderMap]::Missing()
        $w = New-Object ShaderMap+Wad $f.FullName
        for ($k = 0; $k -lt $w.Count; $k++) { [ShaderMap]::Scan(("{0}|#{1:X8}" -f $rel, $w.Hash($k)), $w.Entry($k)) }
        $w.Close()
        $m = [ShaderMap]::Missing()
        if ($m -ne $before) { Write-Host "after ${rel}: $m program(s) still to find" }
    }
    [ShaderMap]::WriteMap($(if ([IO.Path]::IsPathRooted($Map)) { $Map } else { Join-Path (Get-Location) $Map }))
    $m = [ShaderMap]::Missing()
    if ($m) { Write-Host "$m program(s) were not found on the disc and are left out (with their pipeline states)" -ForegroundColor Yellow }
} else {
    if (-not $Out) { throw '-Out <user>\shadercache\pipelines.bin is needed for apply' }
    $MapPath = if ([IO.Path]::IsPathRooted($Map)) { $Map } else { Join-Path (Get-Location) $Map }
    $OutPath = if ([IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path (Get-Location) $Out }
    Write-Host ([ShaderMap]::Apply($MapPath, $Game, $OutPath))
}
