import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;

// NidNames: names unknown import NIDs by hashing candidate SDK function names the way the runtime's
// compute_nid does (first 4 bytes of SHA-1(name + fixed suffix), read little-endian).
//   java NidNames.java <nid hex>[,<nid hex>...] <candidate names file or name>...
// Prints "nid name" for every match and the NIDs left unnamed.
public class NidNames {
    static final byte[] SUFFIX = {0x67, 0x59, 0x65, (byte) 0x99, 0x04, 0x25, 0x04, (byte) 0x90,
                                  0x56, 0x64, 0x27, 0x49, (byte) 0x94, (byte) 0x89, 0x74, 0x1A};

    static long nid(String name) throws Exception {
        MessageDigest sha = MessageDigest.getInstance("SHA-1");
        sha.update(name.getBytes(StandardCharsets.US_ASCII));
        sha.update(SUFFIX);
        byte[] d = sha.digest();
        return (d[0] & 0xFFL) | (d[1] & 0xFFL) << 8 | (d[2] & 0xFFL) << 16 | (d[3] & 0xFFL) << 24;
    }

    public static void main(String[] a) throws Exception {
        Set<Long> want = new TreeSet<>();
        for (String s : a[0].split(",")) want.add(Long.parseLong(s.replaceFirst("^0[xX]", ""), 16));
        List<String> names = new ArrayList<>();
        for (int i = 1; i < a.length; i++) {
            Path p = Path.of(a[i]);
            if (Files.isRegularFile(p)) for (String l : Files.readAllLines(p)) { l = l.trim(); if (!l.isEmpty() && !l.startsWith("#")) names.add(l); }
            else names.add(a[i]);
        }
        Set<Long> found = new TreeSet<>();
        for (String n : names) {
            long h = nid(n);
            if (want.contains(h)) { System.out.printf("%08X %s%n", h, n); found.add(h); }
        }
        for (long w : want) if (!found.contains(w)) System.out.printf("%08X (unnamed)%n", w);
    }
}
