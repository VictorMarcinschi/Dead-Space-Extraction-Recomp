// Program pack statistics (Killzone 2, 2026-11-10): how well the startup precompile's variant rules would guess the
// pixel shader variants the game really draws with. Reads a program pack (tools/discovery/StaticScan.java --pack)
// and a pipeline inventory (userdata/shadercache/pipelines.bin: what earlier runs drew with), applies the rules of
// rsx_d3d12.cpp "program pack" (keep the two in step) and prints the hit rate; no shader is compiled.
//   java tools\rsx\PackStats.java <pack> <pipelines.bin> [--learn <samplers.txt>] [--samplers <samplers.txt>] [--list]
//                                 [--states <states.txt>]
// --states: writes the render states the inventory's pipeline states were built with (tools/rsx/states_<ID>.txt, read
//   by StaticScan --states), and prints how the pack's shader pairs and those states cover the pipeline states drawn.
// --learn: writes "hash kind" lines for the sampler names (SHO third table) the inventory shows bound to a cube map
//   (1), a depth texture with comparison (2) or a volume texture (3); names only seen with 2D textures get 0. The
//   file holds name hashes only (no game bytes): tools/rsx/samplers_<ID>.txt, read by StaticScan --samplers.
// --samplers: kinds from that file instead of the pack's own (a pack written before the kinds were known).
// --list: every inventory variant the rules miss.
// Prints counts, hashes and keys only.
import java.io.IOException;
import java.io.PrintStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.*;

public class PackStats {
    record Sampler(int hash, int unit, int kind) {}
    record Program(long key, int control, int word1, List<Sampler> samplers, byte[] code) {}
    // fp32_out, outputs, depth_export, shadow, cube, volume, glass (PsVariant; rts / rtr are opt-in features: 0)
    record Variant(int fp32, int outputs, int depth, int shadow, int cube, int volume, int glass) {
        public String toString() { return String.format("fp32 %d outputs %d depth %d shadow %X cube %X volume %X glass %X", fp32, outputs, depth, shadow, cube, volume, glass); }
    }
    static class Decoded { int sampled, halfWritten, fullWritten; boolean packs; }

    static int be32(byte[] b, int o) { return ((b[o] & 0xFF) << 24) | ((b[o + 1] & 0xFF) << 16) | ((b[o + 2] & 0xFF) << 8) | (b[o + 3] & 0xFF); }
    static int word(byte[] b, int o) { int v = be32(b, o); return (v >>> 16) | (v << 16); }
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
    static long fpKey(byte[] b) {
        long h = 1469598103934665603L;
        for (int pos = 0; pos + 16 <= b.length; pos += 16) {
            h = hashWords(b, pos, 16, h);
            boolean constant = false;
            for (int k = 1; k <= 3; k++) if ((word(b, pos + 4 * k) & 3) == 2) constant = true;
            int w0 = word(b, pos);
            if (constant) pos += 16;
            if ((w0 & 1) != 0) break;
        }
        return h;
    }
    static long vpKey(byte[] b, int o, int len) {  // (hash_words over host-order words, the renderer's default seed)
        byte[] host = new byte[len];
        for (int k = 0; k < len; k += 4) { host[k] = b[o + k + 3]; host[k + 1] = b[o + k + 2]; host[k + 2] = b[o + k + 1]; host[k + 3] = b[o + k]; }
        return hashWords(host, 0, len, 0x9E3779B97F4A7C15L);
    }
    // rsx_program.cpp decode_fp: the fields the rules use
    static Decoded decode(byte[] b) {
        Decoded d = new Decoded();
        for (int pos = 0; pos + 16 <= b.length; ) {
            int w0 = word(b, pos), w2 = word(b, pos + 8);
            int op = ((w0 >>> 24) & 0x3F) | ((w2 >>> 31) << 6);
            boolean branch = op >= 0x40, constant = false;
            for (int k = 1; k <= 3; k++) if ((word(b, pos + 4 * k) & 3) == 2 && !branch) constant = true;
            int dst = (w0 >>> 1) & 0x3F, unit = (w0 >>> 17) & 0xF;
            boolean half = ((w0 >>> 7) & 1) != 0, noDest = ((w0 >>> 30) & 1) != 0 || op == 0x42;
            if (op == 0x17 || op == 0x18 || op == 0x2F || op == 0x31) d.sampled |= 1 << unit;  // TEX TXP TXL TXB
            if (op == 0x13 || op == 0x24 || op == 0x27 || op == 0x29) d.packs = true;           // PK4 PK2 PKB PK16
            // (KIL, NOP, FENCT, FENCB write nothing)
            if (!noDest && op != 0x12 && op != 0 && op != 0x3E && op != 0x3F && !branch && ((w0 >>> 9) & 0xF) != 0 && dst < 32) {
                if (half) d.halfWritten |= 1 << dst; else d.fullWritten |= 1 << dst;
            }
            pos += constant ? 32 : 16;
            if ((w0 & 1) != 0) break;
        }
        return d;
    }

    // --- the rules (rsx_d3d12.cpp pack_variants) ----------------------------------------------------------------
    static int outputsWritten(Decoded d, boolean fp32) {
        final int[] full = {0, 2, 3, 4}, half = {0, 4, 6, 8};
        int n = 1;
        for (int k = 1; k < 4; k++) if (fp32 ? (d.fullWritten >> full[k] & 1) != 0 : (d.halfWritten >> half[k] & 1) != 0) n = k + 1;
        return n;
    }
    static List<Variant> candidates(Program p, Decoded d, Map<Integer, Integer> kinds) {
        int fp32 = (p.control & 0x40) != 0 ? 1 : 0, depth = (p.control & 0xE) != 0 ? 1 : 0;
        int shadow = 0, cube = 0, volume = 0;
        for (Sampler s : p.samplers) {
            if (s.unit > 15 || (d.sampled >> s.unit & 1) == 0) continue;
            int kind = kinds != null ? kinds.getOrDefault(s.hash, 255) : s.kind;
            if (kind == 1) cube |= 1 << s.unit;
            else if (kind == 2) shadow |= 1 << s.unit;
            else if (kind == 3) volume |= 1 << s.unit;
        }
        // a program that packs writes the G-buffer (four targets); the others are drawn into one target (the output
        // registers written do not tell: H4 / H6 / H8 are scratch registers too)
        int n = d.packs ? 4 : 1;
        List<Variant> out = new ArrayList<>();
        out.add(new Variant(fp32, n, depth, shadow, cube, volume, 0));
        if (n == 1 && fp32 == 0) out.add(new Variant(fp32, n, depth, shadow, cube, volume, 0x40));
        return out;
    }

    public static void main(String[] args) throws IOException {
        String learn = null, samplersFile = null, statesOut = null;
        boolean list = false;
        List<String> files = new ArrayList<>();
        for (int i = 0; i < args.length; i++) {
            if (args[i].equals("--learn")) learn = args[++i];
            else if (args[i].equals("--samplers")) samplersFile = args[++i];
            else if (args[i].equals("--states")) statesOut = args[++i];
            else if (args[i].equals("--list")) list = true;
            else files.add(args[i]);
        }
        Map<Integer, Integer> kinds = null;
        if (samplersFile != null) {
            kinds = new HashMap<>();
            for (String line : Files.readAllLines(Paths.get(samplersFile))) {
                String[] t = line.trim().split("\\s+");
                if (t.length >= 2 && !t[0].startsWith("#")) kinds.put((int) Long.parseLong(t[0], 16), Integer.parseInt(t[1]));
            }
        }
        // the pack
        ByteBuffer b = ByteBuffer.wrap(Files.readAllBytes(Paths.get(files.get(0)))).order(ByteOrder.LITTLE_ENDIAN);
        byte[] magic = new byte[8];
        b.get(magic);
        if (!new String(magic).equals("RFOMPAK1")) { System.out.println("not a program pack"); return; }
        Map<Long, List<Program>> pack = new HashMap<>();
        Set<Long> packVp = new HashSet<>();
        Map<Long, Integer> packVpSuffix = new HashMap<>();  // a program entered n instructions in
        List<Long> vIndex = new ArrayList<>(), fIndex = new ArrayList<>();  // record index -> vertex words hash / fp key
        Set<List<Long>> packPairs = new HashSet<>();                        // { vertex words hash, fp key }
        int nFp = 0, unknownKinds = 0, branching = 0;
        while (b.remaining() >= 5) {
            byte kind = b.get();
            int len = b.getInt();
            if (len < 0 || len > b.remaining()) break;
            int end = b.position() + len;
            if (kind == 'V') {
                byte[] code = new byte[len];
                b.get(code);
                packVp.add(vpKey(code, 0, len));
                vIndex.add(vpKey(code, 0, len));
                for (int s = 16; s < len; s += 16) packVpSuffix.putIfAbsent(vpKey(code, s, len - s), s / 16);
                boolean br = false;  // rsx_d3d12.cpp: scalar opcodes BRA .. CLB without LG2 / EX2 / SIN / COS, word 1 bits 27-31
                for (int k = 0; k + 16 <= len; k += 16) { int sca = (be32(code, k + 4) >>> 27) & 0x1F; if (sca >= 8 && sca <= 18 && (sca < 13 || sca > 16)) br = true; }
                if (br) branching++;
            } else if (kind == 'F') {
                int control = b.getInt(), word1 = b.getInt(), n = b.getShort() & 0xFFFF;
                List<Sampler> s = new ArrayList<>();
                for (int k = 0; k < n; k++) { int h = b.getInt(), u = b.get() & 0xFF, kd = b.get() & 0xFF; s.add(new Sampler(h, u, kd)); if (kd == 255) unknownKinds++; }
                byte[] code = new byte[end - b.position()];
                b.get(code);
                long key = fpKey(code);
                pack.computeIfAbsent(key, k -> new ArrayList<>()).add(new Program(key, control, word1, s, code));
                fIndex.add(key);
                nFp++;
            } else if (kind == 'L') {  // shader pairs: indices of a 'V' and an 'F' record
                for (int k = 0; k + 8 <= len; k += 8) {
                    int vi = b.getInt(), fi = b.getInt();
                    if (vi >= 0 && vi < vIndex.size() && fi >= 0 && fi < fIndex.size()) packPairs.add(List.of(vIndex.get(vi), fIndex.get(fi)));
                }
            }
            b.position(end);
        }
        System.out.printf("pack: %d vertex programs (%d with branches), %d fragment programs (%d keys; %d sampler entries without a kind), %d shader pairs%n",
                          packVp.size(), branching, nFp, pack.size(), unknownKinds, packPairs.size());
        // what the rules would build
        int cand = 0;
        Map<String, Integer> candKinds = new TreeMap<>();
        for (List<Program> ps : pack.values()) {
            Set<Variant> vs = new HashSet<>();
            for (Program p : ps) vs.addAll(candidates(p, decode(p.code), kinds));
            cand += vs.size();
            for (Variant v : vs) candKinds.merge(String.format("outputs %d glass %X fp32 %d depth %d%s%s", v.outputs, v.glass, v.fp32, v.depth, v.cube != 0 ? " cube" : "", v.shadow != 0 ? " shadow" : ""), 1, Integer::sum);
        }
        System.out.printf("rules: %d candidate pixel shader variants (%.2f per program)%n", cand, cand / (double) Math.max(1, pack.size()));
        for (var e : candKinds.entrySet()) System.out.printf("  %5d  %s%n", e.getValue(), e.getKey());
        if (files.size() < 2) return;

        // the inventory
        b = ByteBuffer.wrap(Files.readAllBytes(Paths.get(files.get(1)))).order(ByteOrder.LITTLE_ENDIAN);
        b.position(8);
        int variantSize = b.getInt() >>> 16;
        Map<Long, Set<Variant>> drawn = new HashMap<>();
        Map<Long, byte[]> drawnCode = new HashMap<>();
        Set<Long> invVp = new HashSet<>();
        int invVs = 0, invVsBranch = 0;
        Map<Long, Long> vsProgram = new HashMap<>(), psProgram = new HashMap<>();  // shader key -> vertex words hash / fp key
        Map<Long, Integer> psOutputs = new HashMap<>();
        Set<List<Long>> drawnPairs = new HashSet<>();
        Map<String, Integer> states = new TreeMap<>();
        Map<String, Set<List<Long>>> statePairs = new HashMap<>(), descPairs = new HashMap<>();
        int invPso = 0;
        while (b.remaining() >= 13) {
            byte kind = b.get();
            long recKey = b.getLong();
            int len = b.getInt();
            if (len < 0 || len > b.remaining()) break;
            int end = b.position() + len;
            if (kind == 'V' && len >= 12) {
                b.getInt();
                long bits = b.getLong();
                byte[] le = new byte[len - 12];
                b.get(le);
                invVs++;
                long words = hashWords(le, 0, le.length, 0x9E3779B97F4A7C15L);
                vsProgram.put(recKey, words);
                if (bits != -1) invVsBranch++;
                else invVp.add(words);
            } else if (kind == 'P' && len > 8 + variantSize) {
                long fp = b.getLong();
                int[] v = new int[variantSize / 4];
                for (int k = 0; k < v.length; k++) v[k] = b.getInt();
                byte[] code = new byte[end - b.position()];
                b.get(code);
                Decoded d = decode(code);
                // (records from before RFOM_PS_UNIT_MASK carry every enabled unit: cut to the sampled ones, as the renderer does now)
                drawn.computeIfAbsent(fp, k -> new HashSet<>()).add(new Variant(v[0], v[1], v[2], v[3] & d.sampled, v[4] & d.sampled, v[5] & d.sampled, v[6]));
                drawnCode.put(fp, code);
                psProgram.put(recKey, fp);
                psOutputs.put(recKey, v[1]);
            } else if (kind == 'S' && len == 16 + 656) {
                // D3D12_GRAPHICS_PIPELINE_STATE_DESC (x64, 656 bytes): blend target 0 at 128, rasterizer at 452, depth /
                // stencil at 496, topology type 572, target count 576, target formats 580, depth format 612, samples 616
                long vs = b.getLong(), ps = b.getLong();
                int at = b.position();
                invPso++;
                Long vp = vsProgram.get(vs), fp = psProgram.get(ps);
                if (vp != null && fp != null) {
                    List<Long> pair = List.of(vp, fp);
                    drawnPairs.add(pair);
                    int n = b.getInt(at + 576);
                    StringBuilder fm = new StringBuilder();
                    for (int k = 0; k < n && k < 8; k++) fm.append(k > 0 ? "/" : "").append(b.getInt(at + 580 + 4 * k));
                    String st = String.format("ps outputs %d | targets %d (formats %s) depth format %d samples %d | blend %d, depth test %d write %d func %d, stencil %d, cull %d, topology %d",
                                              psOutputs.get(ps), n, fm, b.getInt(at + 612), b.getInt(at + 616), b.getInt(at + 128), b.getInt(at + 496), b.getInt(at + 500),
                                              b.getInt(at + 504), b.getInt(at + 508), b.getInt(at + 456), b.getInt(at + 572));
                    states.merge(st, 1, Integer::sum);
                    statePairs.computeIfAbsent(st, k -> new HashSet<>()).add(pair);
                    // the state itself (the desc as recorded: no shaders, no root signature), by the pixel shader's outputs
                    byte[] desc = new byte[656];
                    b.get(at, desc);
                    StringBuilder hex = new StringBuilder(psOutputs.get(ps) + " ");
                    for (byte x : desc) hex.append(String.format("%02X", x));
                    descPairs.computeIfAbsent(hex.toString(), k -> new HashSet<>()).add(pair);
                }
            }
            b.position(end);
        }
        int nv = 0;
        for (Set<Variant> s : drawn.values()) nv += s.size();
        int vpFound = 0, vpSuffix = 0;
        Map<Integer, Integer> entry = new TreeMap<>();
        for (long k : invVp) {
            if (packVp.contains(k)) vpFound++;
            else if (packVpSuffix.containsKey(k)) { vpSuffix++; entry.merge(packVpSuffix.get(k), 1, Integer::sum); }
        }
        System.out.printf("inventory: %d vertex shader records (%d with branch bits); %d distinct branch-free programs: %d in the pack as whole programs, "
                          + "%d as a program entered further in (instructions skipped -> programs: %s)%n", invVs, invVsBranch, invVp.size(), vpFound, vpSuffix, entry);
        System.out.printf("inventory: %d fragment programs drawn with %d variants (unit masks cut to the sampled units)%n", drawn.size(), nv);
        // pipeline states: which program pairs the game draws with (the pack's pairs: a lump record's vertex and
        // fragment blob), and with which render states
        if (invPso > 0) {
            int paired = 0, vpInPair = 0, fpInPair = 0;
            Set<Long> pairVp = new HashSet<>(), pairFp = new HashSet<>(), dv = new HashSet<>(), df = new HashSet<>();
            for (List<Long> p : packPairs) { pairVp.add(p.get(0)); pairFp.add(p.get(1)); }
            for (List<Long> p : drawnPairs) { if (packPairs.contains(p)) paired++; dv.add(p.get(0)); df.add(p.get(1)); }
            for (long v : dv) if (pairVp.contains(v)) vpInPair++;
            for (long f : df) if (pairFp.contains(f)) fpInPair++;
            System.out.printf("inventory: %d pipeline states of %d program pairs; %d of those pairs are pack pairs; %d of %d vertex and %d of %d fragment "
                              + "programs drawn with are in some pack pair%n", invPso, drawnPairs.size(), paired, vpInPair, dv.size(), fpInPair, df.size());
            System.out.printf("render states (without the shaders): %d distinct; the most frequent (pipeline states, program pairs):%n", states.size());
            states.entrySet().stream().sorted((x, y) -> y.getValue() - x.getValue()).limit(14)
                  .forEach(e -> System.out.printf("  %5d %5d  %s%n", e.getValue(), statePairs.get(e.getKey()).size(), e.getKey()));
            // how many of the drawn pipeline states the first n states of each output class would give
            List<Map.Entry<String, Set<List<Long>>>> byWeight = new ArrayList<>(descPairs.entrySet());
            byWeight.sort((x, y) -> y.getValue().size() != x.getValue().size() ? y.getValue().size() - x.getValue().size() : x.getKey().compareTo(y.getKey()));
            StringBuilder cover = new StringBuilder();
            for (int n : new int[] {1, 2, 4, 8, 16}) {
                Map<String, Integer> taken = new HashMap<>();
                int got = 0, all = 0;
                for (var e : byWeight) {
                    all += e.getValue().size();
                    if (taken.merge(e.getKey().substring(0, e.getKey().indexOf(' ')), 1, Integer::sum) <= n) got += e.getValue().size();
                }
                cover.append(String.format(" %d -> %d of %d;", n, got, all));
            }
            System.out.printf("states as recorded: %d distinct; pipeline states covered by the first n states per output class:%s%n", descPairs.size(), cover);
            if (statesOut != null) {
                try (PrintStream o = new PrintStream(statesOut)) {
                    o.println("# Killzone 2 render states (tools/rsx/PackStats.java --states, from a pipeline inventory): the pixel shader's output");
                    o.println("# count, the program pairs drawn with the state, and the D3D12 pipeline state description as the renderer records");
                    o.println("# it (656 bytes, no shaders, no root signature), most used first. Render state only, no game bytes. Read by");
                    o.println("# StaticScan --states: the startup precompile builds each pack pair's pipeline states with them.");
                    for (var e : byWeight) {
                        String k = e.getKey();
                        int sp = k.indexOf(' ');
                        o.printf("%s %d %s%n", k.substring(0, sp), e.getValue().size(), k.substring(sp + 1));
                    }
                }
                System.out.println("written: " + statesOut);
            }
        }

        // what in a program tells its outputs and packer bit (no pack needed: the inventory holds the microcode)
        Map<String, Integer> tab = new TreeMap<>();
        for (var e : drawn.entrySet()) {
            Decoded d = decode(drawnCode.get(e.getKey()));
            for (Variant v : e.getValue())
                tab.merge(String.format("drawn outputs %d packer %d fp32 %d | written %d, %s", v.outputs, v.glass >> 6 & 1, v.fp32, outputsWritten(d, v.fp32 != 0),
                                        d.packs ? "packs" : "no pack"), 1, Integer::sum);
        }
        System.out.println("drawn variants by what the program shows:");
        for (var e : tab.entrySet()) System.out.printf("  %4d  %s%n", e.getValue(), e.getKey());

        // sampler kinds the inventory shows
        Map<Integer, int[]> seen = new TreeMap<>();  // hash -> uses as 2D / cube / shadow / volume
        int inPack = 0;
        for (var e : drawn.entrySet()) {
            List<Program> ps = pack.get(e.getKey());
            if (ps == null) continue;
            inPack++;
            Decoded d = decode(ps.get(0).code);
            for (Program p : ps)
                for (Sampler s : p.samplers) {
                    if (s.unit > 15 || (d.sampled >> s.unit & 1) == 0) continue;
                    for (Variant v : e.getValue()) {
                        int k = (v.cube >> s.unit & 1) != 0 ? 1 : (v.shadow >> s.unit & 1) != 0 ? 2 : (v.volume >> s.unit & 1) != 0 ? 3 : 0;
                        seen.computeIfAbsent(s.hash, x -> new int[4])[k]++;
                    }
                }
        }
        System.out.printf("%d of the %d drawn programs are in the pack%n", inPack, drawn.size());
        int mixed = 0;
        Map<Integer, Integer> learned = new TreeMap<>();
        for (var e : seen.entrySet()) {
            int[] c = e.getValue();
            int best = 0, kindsSeen = 0;
            for (int k = 0; k < 4; k++) { if (c[k] > c[best]) best = k; if (c[k] > 0) kindsSeen++; }
            if (kindsSeen > 1) { mixed++; System.out.printf("  sampler %08X: 2D %d, cube %d, shadow %d, volume %d%n", e.getKey(), c[0], c[1], c[2], c[3]); }
            learned.put(e.getKey(), best);
        }
        int[] byKind = new int[4];
        for (int k : learned.values()) byKind[k]++;
        System.out.printf("sampler names seen: %d (2D %d, cube %d, shadow %d, volume %d; %d with more than one kind)%n", learned.size(), byKind[0], byKind[1], byKind[2],
                          byKind[3], mixed);
        if (learn != null) {
            try (PrintStream o = new PrintStream(learn)) {
                o.println("# Killzone 2 sampler kinds (tools/rsx/PackStats.java --learn): SHO sampler name hash, kind (0 = 2D, 1 = cube map,");
                o.println("# 2 = depth texture with comparison, 3 = volume). Name hashes only, no game bytes. Read by StaticScan --samplers.");
                learned.entrySet().stream().sorted(Comparator.comparingLong(e -> Integer.toUnsignedLong(e.getKey())))
                    .forEach(e -> o.printf("%08X %d%n", e.getKey(), e.getValue()));
            }
            System.out.println("written: " + learn);
            if (kinds == null) kinds = learned;
        }

        // the hit rate
        int hit = 0, total = 0, progAll = 0, progAny = 0, missFp32 = 0, missOutputs = 0, missGlass = 0, missUnits = 0, missOther = 0;
        Map<String, Integer> missKinds = new TreeMap<>();
        for (var e : drawn.entrySet()) {
            List<Program> ps = pack.get(e.getKey());
            if (ps == null) continue;
            Set<Variant> c = new HashSet<>();
            for (Program p : ps) c.addAll(candidates(p, decode(p.code), kinds));
            int h = 0;
            if (list) System.out.printf("  program %016x control %08X word1 %08X: drawn %s%n", e.getKey(), ps.get(0).control, ps.get(0).word1, e.getValue());
            for (Variant v : e.getValue()) {
                total++;
                if (c.contains(v)) { h++; continue; }
                Variant g = c.iterator().next();
                String why;
                if (v.fp32 != g.fp32 || v.depth != g.depth) { missFp32++; why = "fp32 / depth"; }
                else if (v.outputs != g.outputs) { missOutputs++; why = "outputs " + g.outputs + " -> " + v.outputs; }
                else if (v.shadow != g.shadow || v.cube != g.cube || v.volume != g.volume) { missUnits++; why = "units"; }
                else if ((v.glass & ~0x40) != 0) { missOther++; why = "glass bits " + Integer.toHexString(v.glass); }
                else { missGlass++; why = "packer bit"; }
                missKinds.merge(why, 1, Integer::sum);
                if (list) System.out.printf("  miss %016x: drawn %s; candidates %s%n", e.getKey(), v, c);
            }
            hit += h;
            if (h == e.getValue().size()) progAll++;
            if (h > 0) progAny++;
        }
        System.out.printf("hit rate: %d of %d drawn variants are candidates (%.1f %%); %d of %d programs with every variant, %d with at least one%n", hit, total,
                          100.0 * hit / Math.max(1, total), progAll, inPack, progAny);
        for (var e : missKinds.entrySet()) System.out.printf("  missed %4d  %s%n", e.getValue(), e.getKey());
        // the old guess, for comparison: one output, no shadow / cube / volume units, no packer bit
        int old = 0;
        for (var e : drawn.entrySet()) {
            List<Program> ps = pack.get(e.getKey());
            if (ps == null) continue;
            Program p = ps.get(0);
            if (e.getValue().contains(new Variant((p.control & 0x40) != 0 ? 1 : 0, 1, (p.control & 0xE) != 0 ? 1 : 0, 0, 0, 0, 0))) old++;
        }
        System.out.printf("the default guess (one output, 2D units, no packer bit) is a drawn variant of %d of %d programs%n", old, inPack);
    }
}
