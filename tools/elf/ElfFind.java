import java.nio.file.*;
import java.util.*;

// Finds NUL-terminated strings in a PS3 ELF (VA = file offset + 0x10000) and every aligned 32-bit
// pointer to them, printing the neighbouring words (luaL_Reg-style {name, func} tables) and the
// function behind an OPD entry.
public class ElfFind {
    static byte[] b;
    static long va(int off) { return off + 0x10000L; }
    static long word(int off) { return ((b[off] & 0xFFL) << 24) | ((b[off + 1] & 0xFFL) << 16) | ((b[off + 2] & 0xFFL) << 8) | (b[off + 3] & 0xFFL); }
    static String fn(long opd) {
        long off = opd - 0x10000;
        if (off < 0 || off + 8 > b.length) return "?";
        return String.format("%08X", word((int) off));
    }
    public static void main(String[] args) throws Exception {
        b = Files.readAllBytes(Paths.get(args[0]));
        for (int i = 1; i < args.length; i++) {
            byte[] pat = (args[i] + "\0").getBytes("US-ASCII");
            outer:
            for (int o = 0; o + pat.length <= b.length; o++) {
                for (int k = 0; k < pat.length; k++) if (b[o + k] != pat[k]) continue outer;
                if (o > 0 && b[o - 1] != 0) continue;  // whole string only
                long v = va(o);
                System.out.printf("\"%s\" at va %08X%n", args[i], v);
                for (int p = 0; p + 4 <= b.length; p += 4) {
                    if (word(p) != v) continue;
                    long prev = p >= 4 ? word(p - 4) : 0, next = p + 8 <= b.length ? word(p + 4) : 0;
                    System.out.printf("  ptr at va %08X: prev %08X next %08X (next as OPD -> %s, prev as OPD -> %s)%n", va(p), prev, next, fn(next), fn(prev));
                }
            }
        }
    }
}
