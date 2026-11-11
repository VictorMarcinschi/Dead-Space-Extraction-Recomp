// Survey a decrypted PS3 PPU ELF: segments, proc_param (SDK version), PRX import tables with NIDs,
// embedded SPU ELFs, strings. Read-only on the ELF; writes reports into <outdir> (keep it under
// gamedata\: the strings come from the game). Written for R2's discovery, moved here for R3.
//   java tools\elf\ElfSurvey.java <elf> <outdir> [--runtime runtime\src] [--names extra_names.txt]
// --runtime: NIDs are named from the runtime's kKnownNames and register_import names, and every
// import is marked "impl" (the runtime registers it) or "MISSING".
import java.io.*;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;
import java.util.regex.*;

public class ElfSurvey {
    static byte[] d;
    static long u32(long o) { return ((d[(int)o]&0xFFL)<<24)|((d[(int)o+1]&0xFFL)<<16)|((d[(int)o+2]&0xFFL)<<8)|(d[(int)o+3]&0xFFL); }
    static int u16(long o) { return ((d[(int)o]&0xFF)<<8)|(d[(int)o+1]&0xFF); }
    static long u64(long o) { return (u32(o)<<32)|u32(o+4); }
    static PrintWriter rep;
    static void P(String s) { System.out.println(s); rep.println(s); }
    static long[][] segs; // type, flags, off, vaddr, filesz, memsz

    static long v2o(long va) {
        for (long[] s : segs) if (s[0]==1 && va>=s[3] && va<s[3]+s[4]) return s[2]+(va-s[3]);
        return -1;
    }
    static long nid(String name) throws Exception {
        byte[] suf = {0x67,0x59,0x65,(byte)0x99,0x04,0x25,0x04,(byte)0x90,0x56,0x64,0x27,0x49,(byte)0x94,(byte)0x89,0x74,0x1A};
        MessageDigest md = MessageDigest.getInstance("SHA-1");
        md.update(name.getBytes("ISO-8859-1")); md.update(suf);
        byte[] h = md.digest();
        return ((h[3]&0xFFL)<<24)|((h[2]&0xFFL)<<16)|((h[1]&0xFFL)<<8)|(h[0]&0xFFL);
    }

    public static void main(String[] a) throws Exception {
        d = Files.readAllBytes(Paths.get(a[0]));
        Files.createDirectories(Paths.get(a[1]));
        rep = new PrintWriter(new FileWriter(Paths.get(a[1], "survey.txt").toFile()));
        Map<Long,String> names = new HashMap<>();
        Set<String> implemented = new HashSet<>();
        boolean haveRuntime = false;
        for (int i = 2; i + 1 < a.length; i += 2) {
            if (a[i].equals("--names")) {
                for (String n : Files.readAllLines(Paths.get(a[i+1]))) { n=n.trim(); if (!n.isEmpty()) names.put(nid(n), n); }
            } else if (a[i].equals("--runtime")) {
                haveRuntime = true;
                Pattern reg = Pattern.compile("register_import\\([^,()]+,\\s*\"([A-Za-z0-9_]+)\"");
                Pattern str = Pattern.compile("\"([A-Za-z_][A-Za-z0-9_]{2,63})\"");
                try (var files = Files.list(Paths.get(a[i+1]))) {
                    for (Path p : (Iterable<Path>) files::iterator) {
                        if (!p.toString().endsWith(".cpp")) continue;
                        String src = Files.readString(p, java.nio.charset.StandardCharsets.ISO_8859_1);
                        Matcher m = reg.matcher(src);
                        while (m.find()) { implemented.add(m.group(1)); names.put(nid(m.group(1)), m.group(1)); }
                        int k = src.indexOf("kKnownNames[]");  // hle.cpp: the name table for NIDs
                        if (k >= 0) {
                            Matcher s = str.matcher(src.substring(k, src.indexOf("};", k)));
                            while (s.find()) names.putIfAbsent(nid(s.group(1)), s.group(1));
                        }
                    }
                }
            }
        }

        long entry = u64(0x18), phoff = u64(0x20), shoff = u64(0x28);
        int phnum = u16(0x38), shnum = u16(0x3C), shstrndx = u16(0x3E);
        segs = new long[phnum][];
        P(String.format("file %s size %d entry(OPD) 0x%X phnum %d shnum %d", Paths.get(a[0]).getFileName(), d.length, entry, phnum, shnum));
        for (int i=0;i<phnum;i++) {
            long o = phoff + i*56L;
            segs[i] = new long[]{u32(o), u32(o+4), u64(o+8), u64(o+16), u64(o+32), u64(o+40)};
            P(String.format("  PT 0x%08X flags %X off 0x%08X vaddr 0x%08X paddr 0x%08X filesz 0x%X memsz 0x%X align 0x%X",
                segs[i][0], segs[i][1], segs[i][2], segs[i][3], u64(o+24), segs[i][4], segs[i][5], u64(o+48)));
        }
        // sys_process_param_t (PT_PROC_PARAM 0x60000001): size, magic 0x13BCC5F6, version, sdk_version
        // (BCD, e.g. 0x00240001 = 2.40), primary prio, primary stack size, malloc page size, ppc seg
        for (long[] s : segs) {
            if (s[0] != 0x60000001L || s[4] < 0x20) continue;
            long o = s[2];
            P(String.format("proc_param at 0x%08X: size 0x%X magic 0x%08X version 0x%X sdk_version 0x%08X prio %d stack 0x%X malloc_pagesize 0x%X",
                s[3], u32(o), u32(o+4), u32(o+8), u32(o+12), (int)u32(o+16), u32(o+20), u32(o+24)));
        }
        if (shnum>0 && shoff + shnum*64L <= d.length) {
            long stroff = u64(shoff + shstrndx*64L + 24);
            P("sections:");
            for (int i=0;i<shnum;i++) {
                long o = shoff + i*64L;
                long nm = u32(o), typ = u32(o+4), flags = u64(o+8), addr = u64(o+16), off = u64(o+24), size = u64(o+32);
                StringBuilder sb = new StringBuilder();
                for (long p = stroff+nm; p < d.length && d[(int)p]!=0 && sb.length()<40; p++) sb.append((char)(d[(int)p]&0xFF));
                P(String.format("  %-24s type %2d flags %3X addr 0x%08X off 0x%08X size 0x%X", sb, typ, flags, addr, off, size));
            }
        }

        // PRX import stub entries (0x2C bytes)
        List<String[]> imports = new ArrayList<>();
        TreeMap<String,Integer> bymod = new TreeMap<>();
        Pattern ident = Pattern.compile("[A-Za-z0-9_]{3,40}");
        for (long[] s : segs) {
            if (s[0]!=1) continue;
            for (long o = s[2]; o + 0x2C <= s[2]+s[4]; o += 4) {
                if ((d[(int)o]&0xFF)!=0x2C || d[(int)o+1]!=0) continue;
                int nfunc = u16(o+6), nvar = u16(o+8);
                if (nfunc==0 && nvar==0) continue;
                long no = v2o(u32(o+16)), fo = v2o(u32(o+20)), so = v2o(u32(o+24));
                if (no<0||fo<0||so<0) continue;
                StringBuilder sb = new StringBuilder();
                for (long p=no; p<d.length && d[(int)p]!=0 && sb.length()<64; p++) sb.append((char)(d[(int)p]&0xFF));
                String mod = sb.toString();
                if (!ident.matcher(mod).matches()) continue;
                if (fo + 4L*nfunc > d.length || so + 4L*nfunc > d.length) continue;
                bymod.merge(mod, nfunc+nvar, Integer::sum);
                for (int k=0;k<nfunc;k++) { long n = u32(fo+4L*k); imports.add(new String[]{mod, String.format("0x%08X", n), String.format("0x%08X", u32(so+4L*k)), names.getOrDefault(n, "?")}); }
                if (nvar>0) { long vo = v2o(u32(o+28)); for (int k=0;k<nvar && vo>=0;k++) { long n = u32(vo+4L*k); imports.add(new String[]{mod+" (var)", String.format("0x%08X", n), "-", names.getOrDefault(n, "?")}); } }
            }
        }
        // per module: total, and (with --runtime) how many the runtime does not register
        TreeMap<String,Integer> missing = new TreeMap<>();
        for (String[] im : imports) if (haveRuntime && !implemented.contains(im[3])) missing.merge(im[0], 1, Integer::sum);
        P(String.format("%nimports: %d entries in %d modules%s", imports.size(), bymod.size(), haveRuntime ? " (missing / total)" : ""));
        for (var e : bymod.entrySet())
            P(haveRuntime ? String.format("  %-28s %3d / %d", e.getKey(), missing.getOrDefault(e.getKey(), 0), e.getValue())
                          : String.format("  %-28s %d", e.getKey(), e.getValue()));
        int known = 0, miss = 0;
        try (PrintWriter w = new PrintWriter(new FileWriter(Paths.get(a[1], "imports.txt").toFile()))) {
            for (String[] im : imports) {
                String mark = !haveRuntime ? "" : implemented.contains(im[3]) ? " impl" : " MISSING";
                w.printf("%-28s %s %s %s%s%n", im[0], im[1], im[2], im[3], mark);
                if (!im[3].equals("?")) known++;
                if (mark.equals(" MISSING")) miss++;
            }
        }
        P(String.format("  named: %d / %d%s", known, imports.size(), haveRuntime ? String.format(", not in the runtime: %d", miss) : ""));

        // embedded SPU ELFs (ELF32 BE, e_machine 0x17)
        List<String> spu = new ArrayList<>();
        for (int i=0; i+0x34 <= d.length; i+=4) {
            if (d[i]!=0x7F||d[i+1]!='E'||d[i+2]!='L'||d[i+3]!='F'||d[i+4]!=1||d[i+5]!=2) continue;
            if (u16(i+0x12)!=0x17) continue;
            long ph = u32(i+0x1C); int pn = u16(i+0x2C); long end = i;
            for (int k=0;k<pn;k++) { long o = i+ph+k*32L; if (o+32>d.length) break; end = Math.max(end, i+u32(o+4)+u32(o+16)); }
            long va = -1; for (long[] s : segs) if (s[0]==1 && i>=s[2] && i<s[2]+s[4]) va = s[3]+(i-s[2]);
            spu.add(String.format("  file 0x%08X va 0x%08X size 0x%X entry 0x%X phnum %d", i, va, end-i, u32(i+0x18), pn));
        }
        P(String.format("%nembedded SPU ELFs: %d", spu.size()));
        for (String s : spu) P(s);

        // strings
        List<String> strs = new ArrayList<>();
        StringBuilder cur = new StringBuilder();
        try (PrintWriter w = new PrintWriter(new FileWriter(Paths.get(a[1], "strings.txt").toFile()))) {
            for (int i=0;i<=d.length;i++) {
                int c = i<d.length ? (d[i]&0xFF) : 0;
                if (c>=0x20 && c<0x7F) cur.append((char)c);
                else { if (cur.length()>=6) { strs.add(cur.toString()); w.printf("%08X %s%n", i-cur.length(), cur); } cur.setLength(0); }
            }
        }
        P(String.format("%nstrings >= 6 chars: %d", strs.size()));
        String[][] pats = {
            {"cell/sce/sys libs", "^(cell|sce|sys)[A-Z][A-Za-z0-9_]+"},
            {"spurs/jobs", "(?i)spurs|jobchain|job_chain|job list|taskset|workload|policy"},
            {"video", "(?i)cellSail|cellVdec|cellDmux|pamf|\\.pam\\b"},
            {"network", "(?i)sceNp|cellNet|cellHttp|cellSsl|matching2"},
            {"engine", "(?i)insomniac|moby|\\.psarc|level_|\\.ig[a-z]{1,3}\\b"},
            {"dev options", "^-[a-z][a-z0-9]{3,}$"},
            {"shaders/render", "(?i)\\.vpo|\\.fpo|rendertarget|msaa|mrt|zcull"},
        };
        for (String[] p : pats) {
            Pattern re = Pattern.compile(p[1]);
            TreeSet<String> hits = new TreeSet<>();
            for (String s : strs) if (re.matcher(s).find()) hits.add(s);
            P(String.format("%n[%s] %d", p[0], hits.size()));
            int n=0; for (String s : hits) { if (n++>=60) break; P("    "+s); }
        }
        rep.close();
    }
}
