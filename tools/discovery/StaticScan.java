// Static program scan (Killzone 2, 2026-11-10: native code first). Looks for guest programs inside a file
// or inside every entry of a .psarc (inflated in memory, nothing written to disk):
//   spu-elf   SPU ELF headers (7F 'ELF', 32-bit big-endian, e_machine 0x17)
//   cg-vp     Cg binary vertex programs   (CgBinaryProgram: profile 0x1B5B sce_vp_rsx)
//   cg-fp     Cg binary fragment programs (CgBinaryProgram: profile 0x1B5C sce_fp_rsx)
//   c0dec0de  the 0xC0DEC0DE marker of WWS-style job images (Heavenly Sword: job header +0x20)
// Prints one line per hit (source, offset, kind, size, FNV-1a of the program bytes) and a summary. Only
// offsets, sizes and hashes are printed (never game bytes); write the output under gamedata\.
//   java tools\discovery\StaticScan.java [--only <name substring>[,...]] [--dump <dir>] [--names] [--keys <file>]
//                                        [--samplers <file>] [--repack <pack> [--pairs-from <listing>]] [--states <file>]
//                                        [--pack <file>] <file|file.psarc> [...]
// (options take effect in the order given: --samplers before --repack, --states after it)
// --pack: the program pack for the renderer's startup precompile (see packProgram; game data: under gamedata\).
// --only: psarc entries whose name contains one of the substrings (the others are not read).
// --dump: writes each distinct program's microcode as vp_<fnv64>.bin / fp_<fnv64>.bin (the RFOM_RSX_SURVEY
// format rfom-shader-test reads; fnv64 of the microcode bytes, as rsx_survey.cpp names them). Game data:
// <dir> must be under gamedata\.
// --names: prints the psarc entry sizes (name, length) and exits.
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.zip.Inflater;

public class StaticScan {
    static final Map<String, Integer> counts = new TreeMap<>();
    static final Map<String, Set<Long>> uniq = new TreeMap<>();
    static PrintStream out = System.out;

    static int be32(byte[] b, int o) { return ((b[o] & 0xFF) << 24) | ((b[o + 1] & 0xFF) << 16) | ((b[o + 2] & 0xFF) << 8) | (b[o + 3] & 0xFF); }
    static int be16(byte[] b, int o) { return ((b[o] & 0xFF) << 8) | (b[o + 1] & 0xFF); }
    static long fnv(byte[] b, int o, int n) {
        long h = 2166136261L;
        for (int k = 0; k < n; k++) { h ^= (b[o + k] & 0xFF); h = (h * 16777619L) & 0xFFFFFFFFL; }
        return h;
    }
    static void hit(String src, long off, String kind, int size, long hash) {
        out.printf("%s\t%08X\t%s\t%X\t%08X%n", src, off, kind, size, hash);
        counts.merge(kind, 1, Integer::sum);
        uniq.computeIfAbsent(kind, k -> new HashSet<>()).add(hash);
    }

    // --find <dir>: the first 32 bytes of each vp_*.bin (vertex programs: no inline constants) and the first 16
    // bytes of each fp_*.bin (its first instruction; programs whose first instruction is followed by a constant
    // slot still match on the instruction itself) searched for in every entry.
    static final Map<String, byte[]> needles = new HashMap<>();
    static final Map<Integer, List<String>> needleIndex = new HashMap<>();
    static void loadNeedles(File dir) throws IOException {
        for (File f : Objects.requireNonNull(dir.listFiles())) {
            String n = f.getName();
            if (!(n.startsWith("vp_") || n.startsWith("fp_")) || !n.endsWith(".bin")) continue;
            byte[] all = readAll(f);
            int len = Math.min(n.startsWith("vp_") ? 32 : 16, all.length);
            if (len < 16) continue;
            byte[] nd = Arrays.copyOf(all, len);
            needles.put(n, nd);
            needleIndex.computeIfAbsent(be32(nd, 0), k -> new ArrayList<>()).add(n);
        }
        System.err.printf("find: %d needles%n", needles.size());
    }
    static void find(String src, byte[] b) {
        for (int o = 0; o + 16 <= b.length; o += 4) {
            List<String> c = needleIndex.get(be32(b, o));
            if (c == null) continue;
            for (String n : c) {
                byte[] nd = needles.get(n);
                if (o + nd.length > b.length) continue;
                boolean eq = true;
                for (int k = 4; k < nd.length && eq; k++) eq = b[o + k] == nd[k];
                if (eq) { out.printf("%s\t%08X\tfound\t%s%n", src, o, n); counts.merge("found " + n.substring(0, 2), 1, Integer::sum); uniq.computeIfAbsent("found " + n.substring(0, 2), k -> new HashSet<>()).add((long) n.hashCode()); }
            }
        }
    }

    // Killzone 2's shader blobs inside RTTIBin lumps (2026-11-10): u32 blob size, 'SHO' 0x08, u32 kind (0 vertex,
    // 1 fragment), header, microcode (a vertex program's is the blob's tail; a fragment program's starts at +0xB0 in
    // the first one located). Not 4-byte aligned in the lumps.
    // SHO layout (decoded 2026-11-10 from the system lump, every blob checked by its size):
    //   +0 'SHO' 08, +4 u32 kind, +8 u16 version (2), +A u16 c1, +C u16 c2, +E u16 c3,
    //   +10 u16 o0 (0x18), +12 o1 = o0 + 8*c1, +14 o2 = o1 + 12*c2, +16 o3 (end of the third, variable table)
    //   vertex   (kind 0) at o3: u16 instruction count, ... +0x12 u16 microcode offset from o3; 16 bytes each
    //   fragment (kind 1) at o3: u32 microcode length, +4 u32, +8 u32 control (e.g. 0x02008400), +0x10 u32
    //            microcode offset from o3. The microcode is what the RSX reads (halfword-swapped words, inline
    //            constants in the 16-byte slots after an instruction that reads one).
    static int shoBad = 0;
    static final Map<String, Integer> shoPrograms = new HashMap<>();  // file name -> uses
    static void scanSho(String src, byte[] b) {
        for (int o = 4; o + 12 <= b.length; o++) {
            if (b[o] != 'S' || b[o + 1] != 'H' || b[o + 2] != 'O' || b[o + 3] != 8) continue;
            int size = be32(b, o - 4), kind = be32(b, o + 4);
            if (kind != 0 && kind != 1) continue;
            if (size < 0x20 || size > 0x40000 || o + size > b.length) {
                // No size word in front: the executable's built-in programs (EBOOT.elf 0xEB1160 on, 2026-11-10) are bare
                // SHO blobs; the size comes from the blob's own tables, accepted only when the header is consistent.
                size = unsizedSho(b, o, kind);
                if (size <= 0) continue;
            }
            int o3 = be16(b, o + 0x16), uc, len;
            if (o3 < 0x18 || o3 + 0x20 > size) { shoBad++; continue; }
            if (kind == 0) {
                int n = be16(b, o + o3), off = be16(b, o + o3 + 0x12);
                uc = o3 + off; len = 16 * n;
            } else {
                len = be32(b, o + o3); uc = o3 + be32(b, o + o3 + 0x10);
            }
            if (len <= 0 || (len & 15) != 0 || uc < o3 || uc + len != size) {
                if (shoBad++ < 20) System.err.printf("sho: %s +%X kind %d size %X: microcode at %X+%X does not end the blob%n", src, o, kind, size, uc, len);
                continue;
            }
            hit(src, o, kind == 0 ? "sho-vp" : "sho-fp", size, kind == 0 ? fnv(b, o + uc, len) : fpMaskedFnv(b, o + uc, len));
            if (dumpDir != null) dumpProgram(kind == 0 ? "vp" : "fp", b, o + uc, len);
            if (packFile != null) {
                // A record holds a vertex blob and, right behind it, its fragment blob (each with its size word):
                // the pair the game draws with (--pack 'L' record). The executable's bare blobs are not paired.
                long id = packProgram(kind, b, o, o3, uc, len);
                boolean sized = be32(b, o - 4) == size;
                if (kind == 0) { pairVp = sized ? id : 0; pairVpEnd = o + size; pairSrc = src; }
                else if (sized && pairVp != 0 && src.equals(pairSrc) && o - 4 == pairVpEnd) pairs.add(new long[] {pairVp, id});
            }
            addKeys(kind == 0 ? "vp" : "fp", b, o + uc, len);
        }
    }

    // A SHO blob's size from its header: version 2, tables at 0x18 / +8*c1 / +12*c2 in order, the microcode last.
    static int unsizedSho(byte[] b, int o, int kind) {
        if (o + 0x18 > b.length || be16(b, o + 8) != 2) return -1;
        int c1 = be16(b, o + 0xA), c2 = be16(b, o + 0xC);
        int o0 = be16(b, o + 0x10), o1 = be16(b, o + 0x12), o2 = be16(b, o + 0x14), o3 = be16(b, o + 0x16);
        if (o0 != 0x18 || o1 != o0 + 8 * c1 || o2 != o1 + 12 * c2 || o3 < o2 || o + o3 + 0x20 > b.length) return -1;
        long end;
        if (kind == 0) end = (long)o3 + be16(b, o + o3 + 0x12) + 16L * be16(b, o + o3);
        else end = (long)o3 + (be32(b, o + o3 + 0x10) & 0xFFFFFFFFL) + (be32(b, o + o3) & 0xFFFFFFFFL);
        return end > o3 && end <= 0x40000 && o + end <= b.length ? (int)end : -1;
    }

    // Fragment programs: the hash leaves the inline-constant slots out (the game patches them; the translation
    // does not depend on them). A slot follows an instruction with a source of type 2 (constant).
    static long fpMaskedFnv(byte[] b, int o, int len) {
        long h = 2166136261L;
        for (int k = 0; k + 16 <= len;) {
            boolean constant = false;
            for (int w = 1; w <= 3; w++) {
                int v = be32(b, o + k + 4 * w);
                int s = (v >>> 16) | (v << 16);
                if ((s & 3) == 2) constant = true;
            }
            for (int j = 0; j < 16; j++) { h ^= (b[o + k + j] & 0xFF); h = (h * 16777619L) & 0xFFFFFFFFL; }
            k += constant ? 32 : 16;
        }
        return h;
    }

    // The renderer's keys (rsx_d3d12.cpp): hash_words = 8-byte little-endian words, h = (h ^ w) * 0xFF51AFD7ED558CCD,
    // h ^= h >> 32, then h ^ (h >> 29) per call. Fragment: fp.key chains hash_words over each 16-byte instruction
    // (seed 1469598103934665603), skipping constant slots, up to the instruction with the end bit. Vertex: the
    // static key is hash_words over the instruction words as the renderer holds them (host-order u32: the disc's
    // big-endian words byte-swapped), default seed 0x9E3779B97F4A7C15.
    static long hashWords(byte[] p, int o, int n, long h) {
        int i = 0;
        for (; i + 8 <= n; i += 8) {
            long w = 0;
            for (int k = 7; k >= 0; k--) w = (w << 8) | (p[o + i + k] & 0xFFL);
            h = (h ^ w) * 0xFF51AFD7ED558CCDL;
            h ^= h >>> 32;
        }
        for (; i < n; i++) h = (h ^ (p[o + i] & 0xFFL)) * 0x100000001B3L;
        return h ^ (h >>> 29);
    }
    static long fpKey(byte[] b, int o, int len) {
        long h = 1469598103934665603L;
        for (int pos = 0; pos + 16 <= len; pos += 16) {
            h = hashWords(b, o + pos, 16, h);
            boolean constant = false;
            for (int k = 1; k <= 3; k++) { int x = be32(b, o + pos + 4 * k); if ((((x >>> 16) | (x << 16)) & 3) == 2) constant = true; }
            int w0 = be32(b, o + pos);
            if (constant) pos += 16;
            if ((((w0 >>> 16) | (w0 << 16)) & 1) != 0) break;
        }
        return h;
    }
    static long vpKey(byte[] b, int o, int len) {
        byte[] host = new byte[len];
        for (int k = 0; k < len; k += 4) { host[k] = b[o + k + 3]; host[k + 1] = b[o + k + 2]; host[k + 2] = b[o + k + 1]; host[k + 3] = b[o + k]; }
        return hashWords(host, 0, len, 0x9E3779B97F4A7C15L);
    }
    static final Map<Long, String> staticKeys = new TreeMap<>();  // key -> "vp" / "fp" / "vp-suffix"
    static void addKeys(String kind, byte[] b, int o, int len) {
        if (kind.equals("fp")) { staticKeys.putIfAbsent(fpKey(b, o, len), "fp"); return; }
        staticKeys.put(vpKey(b, o, len), "vp");
        for (int s = 16; s < len; s += 16) staticKeys.putIfAbsent(vpKey(b, o + s, len - s), "vp-suffix");  // (started inside: survey vp_ee1b...)
    }

    // --pack <file>: the program pack the renderer's startup precompile reads (RFOM_RSX_PACK, rsx_d3d12.cpp
    // "program pack"): every distinct program with what its shader depends on besides the microcode.
    //   file   "RFOMPAK1", then records: u8 kind ('V' / 'F' / 'L' / 'S'), u32 body length (little-endian), body
    //   'V'    the microcode (16 bytes per instruction, as on the disc)
    //   'F'    u32 SHADER_CONTROL (SHO fragment header +8), u32 the header's word at +4, u16 n, n x { u32 sampler
    //          name hash, u8 texture unit, u8 kind } (the SHO's third table: 8-byte entries { hash, unit }; kind
    //          from --samplers: 0 = 2D, 1 = cube, 2 = shadow (depth comparison), 3 = volume, 255 = not known),
    //          then the microcode
    // Distinct = by the renderer's key (fragment: with the control word and the sampler table, which could differ
    // between two blobs of the same instructions). Game data: the file must be under gamedata\.
    // --samplers <file>: "hash kind" lines (tools/rsx/samplers_<ID>.txt, written by tools/rsx/PackStats.java from a
    // pipeline inventory: which sampler names the game binds cube / shadow / volume textures to).
    static File packFile = null;
    static final Map<Long, byte[]> packRecords = new LinkedHashMap<>();
    static final Map<Integer, Integer> samplerKinds = new HashMap<>();
    static int packBadTables = 0;
    //   'L'    the shader pairs: n x { u32 index of a 'V' record, u32 index of an 'F' record } (file order, from 0).
    //          A lump record holds a vertex blob with its fragment blob behind it; the precompile builds one pipeline
    //          state per pair so that the driver has compiled both before the game draws with them.
    //   'S'    a render state the game draws with: u32 pixel shader outputs, u32 weight (program pairs drawn with it),
    //          then the D3D12 pipeline state description as the renderer records it (no shaders); from --states
    //          <file> (tools/rsx/states_<ID>.txt, written by PackStats --states from a pipeline inventory), most used
    //          first. Render state, not game data.
    static final List<byte[]> stateRecords = new ArrayList<>();
    static void loadStates(File f) throws IOException {
        stateRecords.clear();
        for (String line : new String(readAll(f), StandardCharsets.UTF_8).split("\n")) {
            String[] t = line.trim().split("\\s+");
            if (t.length < 3 || t[0].startsWith("#") || (t[2].length() & 1) != 0) continue;
            ByteArrayOutputStream body = new ByteArrayOutputStream();
            le32(body, Integer.parseInt(t[0]));
            le32(body, Integer.parseInt(t[1]));
            for (int k = 0; k < t[2].length(); k += 2) body.write(Integer.parseInt(t[2].substring(k, k + 2), 16));
            ByteArrayOutputStream rec = new ByteArrayOutputStream();
            rec.write('S');
            le32(rec, body.size());
            rec.writeBytes(body.toByteArray());
            stateRecords.add(rec.toByteArray());
        }
    }
    static final List<long[]> pairs = new ArrayList<>();  // { vertex record id, fragment record id }
    static long pairVp = 0;
    static int pairVpEnd = 0;
    static String pairSrc = null;
    static void le32(ByteArrayOutputStream s, int v) { s.write(v); s.write(v >>> 8); s.write(v >>> 16); s.write(v >>> 24); }
    static int le32at(byte[] d, int o) { return (d[o] & 0xFF) | (d[o + 1] & 0xFF) << 8 | (d[o + 2] & 0xFF) << 16 | (d[o + 3] & 0xFF) << 24; }
    static long packProgram(int kind, byte[] b, int o, int o3, int uc, int len) {
        ByteArrayOutputStream body = new ByteArrayOutputStream();
        long id;
        if (kind == 0) {
            id = vpKey(b, o + uc, len);
        } else {
            int c3 = be16(b, o + 0xE), o2 = be16(b, o + 0x14);
            if (o2 + 8 * c3 > o3) { packBadTables++; c3 = 0; }
            le32(body, be32(b, o + o3 + 8));
            le32(body, be32(b, o + o3 + 4));
            body.write(c3); body.write(c3 >>> 8);
            for (int k = 0; k < c3; k++) {
                int hash = be32(b, o + o2 + 8 * k), unit = be32(b, o + o2 + 8 * k + 4);
                le32(body, hash);
                body.write(unit);
                body.write(samplerKinds.getOrDefault(hash, 255));
            }
            id = hashWords(body.toByteArray(), 0, body.size(), fpKey(b, o + uc, len)) | 1L << 63;  // (never a vertex key's twin)
        }
        if (id == 0) id = 1;  // (0 = no vertex blob before, scanSho)
        if (packRecords.containsKey(id)) return id;
        body.write(b, o + uc, len);
        ByteArrayOutputStream rec = new ByteArrayOutputStream();
        rec.write(kind == 0 ? 'V' : 'F');
        le32(rec, body.size());
        rec.writeBytes(body.toByteArray());
        packRecords.put(id, rec.toByteArray());
        return id;
    }
    // --repack <pack>: the records of an existing pack again (with --samplers: their sampler kinds set from the
    // list), so that a new kind list does not need another scan of the archive
    static void repack(File f) throws IOException {
        byte[] d = readAll(f);
        if (d.length < 8 || !new String(d, 0, 8, StandardCharsets.US_ASCII).equals("RFOMPAK1")) throw new IOException(f + ": not a program pack");
        List<Long> vIds = new ArrayList<>(), fIds = new ArrayList<>();
        for (int at = 8; at + 5 <= d.length; ) {
            int len = le32at(d, at + 1);
            if (len < 0 || at + 5 + len > d.length) break;
            byte[] rec = Arrays.copyOfRange(d, at, at + 5 + len);
            at += 5 + len;
            if (rec[0] == 'S') { stateRecords.add(rec); continue; }  // (kept unless --states follows)
            if (rec[0] == 'L') {  // (its indices become record ids again; written anew at the end)
                for (int o = 5; o + 8 <= rec.length; o += 8) {
                    int vi = le32at(rec, o), fi = le32at(rec, o + 4);
                    if (vi >= 0 && vi < vIds.size() && fi >= 0 && fi < fIds.size()) pairs.add(new long[] {vIds.get(vi), fIds.get(fi)});
                }
                continue;
            }
            if (rec[0] == 'F' && len >= 10 && !samplerKinds.isEmpty()) {
                int n = (rec[13] & 0xFF) | (rec[14] & 0xFF) << 8;
                for (int k = 0; k < n && 15 + 6 * k + 6 <= rec.length; k++) {
                    int o = 15 + 6 * k;
                    rec[o + 5] = (byte) (int) samplerKinds.getOrDefault(le32at(rec, o), 255);
                }
            }
            long id = packRecords.size() + 1;
            (rec[0] == 'V' ? vIds : fIds).add(id);
            packRecords.put(id, rec);
        }
    }
    // --pairs-from <listing>: the shader pairs from a scan's own listing (this tool's standard output: source,
    // offset, kind, size, hash per blob) for the pack given with --repack before it: a fragment blob 4 bytes behind
    // the end of a vertex blob in the same source. For a pack written before the pairs were recorded, without
    // reading the archive again; programs are matched by the listing's 32-bit hashes of their microcode.
    static void pairsFrom(File listing) throws IOException {
        Map<Long, List<Long>> byHash = new HashMap<>();  // kind << 32 | hash -> record ids
        for (var e : packRecords.entrySet()) {
            byte[] rec = e.getValue();
            long key;
            if (rec[0] == 'V') key = fnv(rec, 5, rec.length - 5);
            else if (rec[0] == 'F') { int at = 15 + 6 * ((rec[13] & 0xFF) | (rec[14] & 0xFF) << 8); key = 1L << 32 | fpMaskedFnv(rec, at, rec.length - at); }
            else continue;
            byHash.computeIfAbsent(key, k -> new ArrayList<>()).add(e.getKey());
        }
        Set<Long> seen = new HashSet<>();
        for (long[] p : pairs) seen.add(p[0] * 1_000_003L + p[1]);
        String src = null;
        long end = -1, vpHash = 0;
        int blobs = 0, unmatched = 0;
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(listing), StandardCharsets.UTF_8))) {
            for (String line; (line = r.readLine()) != null; ) {
                String[] t = line.split("\t");
                if (t.length < 5) continue;
                long off = Long.parseLong(t[1], 16), size = Long.parseLong(t[3], 16), hash = Long.parseLong(t[4], 16);
                if (t[2].equals("sho-vp")) { src = t[0]; end = off + size; vpHash = hash; continue; }
                if (!t[2].equals("sho-fp") || !t[0].equals(src) || off - 4 != end) { if (!t[2].equals("sho-fp")) end = -1; continue; }
                blobs++;
                List<Long> vs = byHash.get(vpHash), fs = byHash.get(1L << 32 | hash);
                if (vs == null || fs == null) { unmatched++; continue; }
                for (long v : vs) for (long f : fs) if (seen.add(v * 1_000_003L + f)) pairs.add(new long[] {v, f});
            }
        }
        System.err.printf("  pairs from %s: %d fragment blobs behind a vertex blob, %d not matched to pack records, %d distinct pairs%n", listing, blobs, unmatched,
                          pairs.size());
    }
    static void loadSamplers(File f) throws IOException {
        for (String line : new String(readAll(f), StandardCharsets.UTF_8).split("\n")) {
            String[] t = line.trim().split("\\s+");
            if (t.length >= 2 && !t[0].startsWith("#")) samplerKinds.put((int) Long.parseLong(t[0], 16), Integer.parseInt(t[1]));
        }
    }

    static void dumpProgram(String kind, byte[] b, int o, int len) {
        long h = 0xcbf29ce484222325L;
        for (int k = 0; k < len; k++) { h ^= (b[o + k] & 0xFF); h *= 0x100000001b3L; }
        String name = String.format("%s_%016x.bin", kind, h);
        if (shoPrograms.merge(name, 1, Integer::sum) > 1) return;
        try (FileOutputStream fo = new FileOutputStream(new File(dumpDir, name))) { fo.write(b, o, len); } catch (IOException ex) { throw new UncheckedIOException(ex); }
    }

    static void scan(String src, byte[] b) {
        if (!needles.isEmpty()) { find(src, b); return; }
        scanSho(src, b);
        for (int o = 0; o + 64 <= b.length; o += 4) {
            int w = be32(b, o);
            if (w == 0x7F454C46 && b[o + 4] == 1 && b[o + 5] == 2 && be16(b, o + 18) == 0x17) {
                // size: the end of the furthest section / program header table entry
                int phoff = be32(b, o + 28), phent = be16(b, o + 42), phnum = be16(b, o + 44);
                int shoff = be32(b, o + 32), shent = be16(b, o + 46), shnum = be16(b, o + 48);
                long end = Math.max(52, (long) shoff + (long) shent * shnum);
                for (int k = 0; k < phnum && o + phoff + (k + 1) * phent <= b.length; k++) {
                    int p = o + phoff + k * phent;
                    end = Math.max(end, (long) (be32(b, p + 4) & 0xFFFFFFFFL) + (be32(b, p + 16) & 0xFFFFFFFFL));
                }
                int size = (int) Math.min(end, b.length - o);
                hit(src, o, "spu-elf", size, fnv(b, o, size));
            } else if ((w == 0x1B5B || w == 0x1B5C) && o + 32 <= b.length) {
                // CgBinaryProgram { profile, binaryFormatRevision, totalSize, parameterCount, parameterArray,
                //                   program, ucodeSize, ucode }
                int rev = be32(b, o + 4), total = be32(b, o + 8), ucSize = be32(b, o + 24), uc = be32(b, o + 28);
                if (rev <= 0 || rev > 0x10 || total <= 32 || total > 0x100000 || o + total > b.length) continue;
                if (ucSize <= 0 || (ucSize & 15) != 0 || uc < 32 || uc + ucSize > total) continue;
                hit(src, o, w == 0x1B5B ? "cg-vp" : "cg-fp", total, fnv(b, o + uc, ucSize));
                if (dumpDir != null) {
                    long h = 0xcbf29ce484222325L;
                    for (int k = 0; k < ucSize; k++) { h ^= (b[o + uc + k] & 0xFF); h *= 0x100000001b3L; }
                    File df = new File(dumpDir, String.format("%s_%016x.bin", w == 0x1B5B ? "vp" : "fp", h));
                    if (!df.exists()) try (FileOutputStream fo = new FileOutputStream(df)) { fo.write(b, o + uc, ucSize); } catch (IOException ex) { throw new UncheckedIOException(ex); }
                }
            } else if (w == 0xC0DEC0DE) {
                hit(src, o, "c0dec0de", 0, 0);
            }
        }
    }

    static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) { return in.readAllBytes(); }
    }

    // psarc v1.x: header 32 bytes, TOC entries (MD5 16, block index u32, length u40, offset u40), then a u16 / u24 /
    // u32 block size table; entry 0 is the manifest (newline-separated names of entries 1..n).
    static void scanPsarc(File f) throws IOException {
        try (RandomAccessFile r = new RandomAccessFile(f, "r")) {
            byte[] h = new byte[32];
            r.readFully(h);
            if (be32(h, 0) != 0x50534152) throw new IOException("not a psarc");
            int tocLen = be32(h, 12), entSize = be32(h, 16), n = be32(h, 20), block = be32(h, 24);
            byte[] toc = new byte[tocLen - 32];
            r.readFully(toc);
            int bsz = block <= 0x10000 ? 2 : block <= 0x1000000 ? 3 : 4;
            int tabOff = n * entSize;
            String[] names = null;
            for (int e = 0; e < n; e++) {
                int p = e * entSize;
                int bi = be32(toc, p + 16);
                long len = ((long) (toc[p + 20] & 0xFF) << 32) | (be32(toc, p + 21) & 0xFFFFFFFFL);
                long off = ((long) (toc[p + 25] & 0xFF) << 32) | (be32(toc, p + 26) & 0xFFFFFFFFL);
                if (len > Integer.MAX_VALUE - 16) { System.err.printf("entry %d too large, skipped%n", e); continue; }
                if (e > 0 && !listNames && !seenData.add(off)) { counts.merge("(duplicate entries)", 1, Integer::sum); continue; }  // (Lumps/ and lumps/ name the same data)
                if (e > 0) {
                    String nm = names != null && e - 1 < names.length ? names[e - 1] : ("entry" + e);
                    if (listNames) { out.printf("%s\t%d%n", nm, len); continue; }
                    if (only != null) {
                        boolean want = false;
                        for (String s : only) want |= nm.toLowerCase().contains(s.toLowerCase());
                        if (!want) continue;
                    }
                }
                byte[] data = new byte[(int) len];
                int got = 0;
                r.seek(off);
                Inflater inf = new Inflater();
                for (int k = bi; got < len; k++) {
                    int q = tabOff + k * bsz, z = 0;
                    for (int j = 0; j < bsz; j++) z = (z << 8) | (toc[q + j] & 0xFF);
                    int stored = z == 0 ? block : z;
                    byte[] cb = new byte[stored];
                    r.readFully(cb);
                    int want = (int) Math.min(block, len - got);
                    if (stored == want && !(stored > 2 && cb[0] == 0x78 && (cb[1] == (byte) 0xDA || cb[1] == (byte) 0x9C || cb[1] == 0x01))) {
                        System.arraycopy(cb, 0, data, got, stored);
                        got += stored;
                        continue;
                    }
                    inf.reset();
                    inf.setInput(cb);
                    try { got += inf.inflate(data, got, want); } catch (java.util.zip.DataFormatException ex) { throw new IOException(ex); }
                }
                inf.end();
                if (e == 0) { names = new String(data, StandardCharsets.UTF_8).split("\n"); continue; }
                String name = names != null && e - 1 < names.length ? names[e - 1] : ("entry" + e);
                scan(name, data);
                counts.merge("(entries)", 1, Integer::sum);
                counts.merge("(MB inflated)", 0, Integer::sum);
                inflated += len;
            }
        }
    }
    static long inflated = 0;
    static final Set<Long> seenData = new HashSet<>();
    static String[] only = null;
    static File dumpDir = null;
    static boolean listNames = false;
    static File keysFile = null, checkDir = null;

    public static void main(String[] args) throws IOException {
        for (int i = 0; i < args.length; i++) {
            String a = args[i];
            if (a.equals("--only")) { only = args[++i].split(","); continue; }
            if (a.equals("--dump")) { dumpDir = new File(args[++i]); dumpDir.mkdirs(); continue; }
            if (a.equals("--names")) { listNames = true; continue; }
            if (a.equals("--find")) { loadNeedles(new File(args[++i])); continue; }
            if (a.equals("--keys")) { keysFile = new File(args[++i]); continue; }
            if (a.equals("--check-survey")) { checkDir = new File(args[++i]); continue; }
            if (a.equals("--pack")) { packFile = new File(args[++i]); continue; }
            if (a.equals("--samplers")) { loadSamplers(new File(args[++i])); continue; }
            if (a.equals("--repack")) { repack(new File(args[++i])); continue; }
            if (a.equals("--pairs-from")) { pairsFrom(new File(args[++i])); continue; }
            if (a.equals("--states")) { loadStates(new File(args[++i])); continue; }
            File f = new File(a);
            if (a.toLowerCase().endsWith(".psarc")) scanPsarc(f);
            else scan(f.getName(), readAll(f));
        }
        System.err.println("summary (hits / distinct program hashes):");
        for (var e : counts.entrySet())
            if (!e.getKey().startsWith("(")) System.err.printf("  %-9s %6d / %d%n", e.getKey(), e.getValue(), uniq.get(e.getKey()).size());
        if (inflated > 0) System.err.printf("  psarc entries %d, %.1f MB inflated%n", counts.getOrDefault("(entries)", 0), inflated / 1048576.0);
        System.err.printf("  SHO blobs that did not parse: %d; programs written: %d%n", shoBad, shoPrograms.size());
        if (keysFile != null) {
            try (PrintStream ks = new PrintStream(new FileOutputStream(keysFile))) {
                ks.println("# Killzone 2 static RSX program list (tools/discovery/StaticScan.java --keys): renderer keys only, no game bytes.");
                ks.println("# vp <key>: a vertex program's code from its first instruction; vp-suffix: the same program entered further in;");
                ks.println("# fp <key>: a fragment program's fp.key (instructions without the inline constants).");
                for (var e : staticKeys.entrySet()) ks.printf("%s %016x%n", e.getValue(), e.getKey());
            }
            Map<String, Integer> byKind = new TreeMap<>();
            for (String k : staticKeys.values()) byKind.merge(k, 1, Integer::sum);
            System.err.printf("  keys written to %s: %s%n", keysFile, byKind);
        }
        if (packFile != null) {
            int nv = 0, nf = 0, np = 0;
            try (OutputStream ps = new BufferedOutputStream(new FileOutputStream(packFile))) {
                ps.write("RFOMPAK1".getBytes(StandardCharsets.US_ASCII));
                Map<Long, Integer> index = new HashMap<>();  // record id -> index among its kind
                for (var e : packRecords.entrySet()) {
                    byte[] r = e.getValue();
                    ps.write(r);
                    index.put(e.getKey(), r[0] == 'V' ? nv++ : nf++);
                }
                ByteArrayOutputStream links = new ByteArrayOutputStream();
                Set<Long> seen = new HashSet<>();
                for (long[] p : pairs) {
                    Integer vi = index.get(p[0]), fi = index.get(p[1]);
                    if (vi == null || fi == null || !seen.add((long) vi << 32 | fi)) continue;
                    le32(links, vi);
                    le32(links, fi);
                }
                np = links.size() / 8;
                if (np > 0) {
                    ByteArrayOutputStream head = new ByteArrayOutputStream();
                    head.write('L');
                    le32(head, links.size());
                    ps.write(head.toByteArray());
                    ps.write(links.toByteArray());
                }
                for (byte[] r : stateRecords) ps.write(r);
            }
            System.err.printf("  pack written to %s: %d vertex, %d fragment programs, %d shader pairs, %d render states (%d sampler kinds given; %d sampler "
                              + "tables that did not fit)%n", packFile, nv, nf, np, stateRecords.size(), samplerKinds.size(), packBadTables);
        }
        if (checkDir != null) {
            int[] found = new int[2], total = new int[2];
            Set<Long> fpSeen = new HashSet<>();
            List<String> missing = new ArrayList<>();
            for (File f : Objects.requireNonNull(checkDir.listFiles())) {
                String n = f.getName();
                boolean vp = n.startsWith("vp_"), fp = n.startsWith("fp_");
                if (!(vp || fp) || !n.endsWith(".bin")) continue;
                byte[] d = readAll(f);
                long key = vp ? vpKey(d, 0, d.length & ~15) : fpKey(d, 0, d.length);
                if (fp && !fpSeen.add(key)) continue;  // (survey files differ only in their constants)
                int t = vp ? 0 : 1;
                total[t]++;
                if (staticKeys.containsKey(key)) found[t]++; else missing.add(n);
            }
            System.err.printf("  survey check: vertex %d of %d found statically, fragment %d of %d (distinct fp.key)%n", found[0], total[0], found[1], total[1]);
            for (int k = 0; k < Math.min(20, missing.size()); k++) System.err.println("    not found: " + missing.get(k));
        }
    }
}
