// Finds memory that tells two game states apart in RFOM_MEM_SNAP snapshots: prints the 32-bit words (and
// single bytes inside changing words) that hold one value in every snapshot of state A and any other
// value in every snapshot of state B (the value printed is the first B snapshot's).
//   java tools\shots\MemState.java <base address (hex)> <A1.bin,A2.bin,...> <B1.bin,B2.bin,...>
// The snapshots are game memory: keep them in gamedata\.
import java.nio.*;
import java.nio.file.*;

public class MemState {
    public static void main(String[] a) throws Exception {
        long base = Long.parseLong(a[0], 16);
        String[] fa = a[1].split(","), fb = a[2].split(",");
        ByteBuffer[] A = new ByteBuffer[fa.length], B = new ByteBuffer[fb.length];
        for (int i = 0; i < fa.length; i++) A[i] = ByteBuffer.wrap(Files.readAllBytes(Paths.get(fa[i])));
        for (int i = 0; i < fb.length; i++) B[i] = ByteBuffer.wrap(Files.readAllBytes(Paths.get(fb[i])));
        int n = A[0].capacity(), hits = 0;
        for (int o = 0; o + 4 <= n; o += 4) {
            int va = A[0].getInt(o), vb = B[0].getInt(o);
            if (va == vb) continue;
            boolean ok = true;
            for (ByteBuffer x : A) if (x.getInt(o) != va) { ok = false; break; }
            if (ok) for (ByteBuffer x : B) if (x.getInt(o) == va) { ok = false; break; }
            if (ok) { System.out.printf("%08X  word  %08X -> %08X%n", base + o, va, vb); hits++; continue; }
            for (int k = 0; k < 4; k++) {
                byte ba = A[0].get(o + k), bb = B[0].get(o + k);
                if (ba == bb) continue;
                boolean okb = true;
                for (ByteBuffer x : A) if (x.get(o + k) != ba) { okb = false; break; }
                if (okb) for (ByteBuffer x : B) if (x.get(o + k) == ba) { okb = false; break; }
                if (okb) { System.out.printf("%08X  byte  %02X -> %02X%n", base + o + k, ba, bb); hits++; }
            }
        }
        System.out.println(hits + " hits");
    }
}
