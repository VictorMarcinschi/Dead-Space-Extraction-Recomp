// Finds big-endian floats in RFOM_MEM_SNAP snapshots that follow an input: given snapshots taken with a
// control at rest (A), pushed one way (B) and pushed the other way (E), prints the addresses whose float
// moves away from its rest value in opposite directions in B and E. More snapshots are printed alongside.
//   java tools\shots\MemDiff.java <ranges: addr+len[,addr+len...] (hex)> <min change> <A.bin> <B.bin> <E.bin> [more.bin ...]
// Output: guest address and the value in every snapshot. The snapshots are game memory: keep them in gamedata\.
import java.io.*;
import java.nio.*;
import java.nio.channels.FileChannel;
import java.nio.file.*;

public class MemDiff {
    public static void main(String[] a) throws Exception {
        String[] rs = a[0].split(",");
        long[] base = new long[rs.length], len = new long[rs.length];
        for (int i = 0; i < rs.length; i++) { String[] p = rs[i].split("[+]"); base[i] = Long.parseLong(p[0], 16); len[i] = Long.parseLong(p[1], 16); }
        float min = Float.parseFloat(a[1]);
        int n = a.length - 2;
        ByteBuffer[] b = new ByteBuffer[n];
        for (int i = 0; i < n; i++)
            try (FileChannel ch = FileChannel.open(Paths.get(a[2 + i]), StandardOpenOption.READ)) {
                b[i] = ByteBuffer.allocate((int) ch.size());
                while (b[i].hasRemaining() && ch.read(b[i]) > 0) { }
                b[i].order(ByteOrder.BIG_ENDIAN);
            }
        long off = 0;
        int hits = 0;
        for (int r = 0; r < rs.length; r++) {
            for (long o = 0; o + 4 <= len[r]; o += 4) {
                int at = (int) (off + o);
                float A = b[0].getFloat(at), B = b[1].getFloat(at), E = b[2].getFloat(at);
                if (!(Math.abs(A) < 1e6f) || !(Math.abs(B) < 1e6f) || !(Math.abs(E) < 1e6f)) continue;
                float dB = B - A, dE = E - A;
                if (Math.abs(dB) < min || Math.abs(dE) < min || (dB > 0) == (dE > 0)) continue;
                StringBuilder sb = new StringBuilder(String.format("%08X", base[r] + o));
                for (int i = 0; i < n; i++) sb.append(String.format(" %12.5f", b[i].getFloat(at)));
                System.out.println(sb);
                if (++hits >= 400) { System.out.println("... more than 400 hits, raise the minimum change"); return; }
            }
            off += len[r];
        }
        System.out.println(hits + " hits");
    }
}
