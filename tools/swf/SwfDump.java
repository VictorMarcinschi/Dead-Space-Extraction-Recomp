// Lists the tags of a Flash / Scaleform .swf and disassembles its ActionScript 2 bytecode (DoAction,
// DoInitAction, sprite frames, clip actions, button actions) with file offsets, for finding patch
// sites in the game's UI. Read-only. Single-file Java:
//   java tools\swf\SwfDump.java <file.swf> [-strings]
import java.io.*;
import java.nio.file.*;
import java.util.*;
import java.util.zip.Inflater;

public class SwfDump {
    static byte[] d;
    static PrintStream out = System.out;

    static int u8(int p) { return d[p] & 0xFF; }
    static int u16(int p) { return u8(p) | (u8(p + 1) << 8); }
    static int u32(int p) { return u16(p) | (u16(p + 2) << 16); }
    static String cstr(int p) {
        int e = p;
        while (d[e] != 0) e++;
        return new String(d, p, e - p, java.nio.charset.StandardCharsets.UTF_8);
    }
    static int cstrEnd(int p) { while (d[p] != 0) p++; return p + 1; }
    static String q(String s) { return "\"" + s.replace("\n", "\\n").replace("\r", "\\r") + "\""; }

    static final Map<Integer, String> NAMES = new HashMap<>();
    static {
        String[] n = {
            "00 End", "04 NextFrame", "05 PrevFrame", "06 Play", "07 Stop", "08 ToggleQuality", "09 StopSounds",
            "0A Add", "0B Subtract", "0C Multiply", "0D Divide", "0E Equals", "0F Less", "10 And", "11 Or",
            "12 Not", "13 StringEquals", "14 StringLength", "15 StringExtract", "17 Pop", "18 ToInteger",
            "1C GetVariable", "1D SetVariable", "20 SetTarget2", "21 StringAdd", "22 GetProperty",
            "23 SetProperty", "24 CloneSprite", "25 RemoveSprite", "26 Trace", "27 StartDrag", "28 EndDrag",
            "29 StringLess", "2A Throw", "2B CastOp", "2C ImplementsOp", "30 RandomNumber", "31 MBStringLength",
            "32 CharToAscii", "33 AsciiToChar", "34 GetTime", "35 MBStringExtract", "36 MBCharToAscii",
            "37 MBAsciiToChar", "3A Delete", "3B Delete2", "3C DefineLocal", "3D CallFunction", "3E Return",
            "3F Modulo", "40 NewObject", "41 DefineLocal2", "42 InitArray", "43 InitObject", "44 TypeOf",
            "45 TargetPath", "46 Enumerate", "47 Add2", "48 Less2", "49 Equals2", "4A ToNumber", "4B ToString",
            "4C PushDuplicate", "4D StackSwap", "4E GetMember", "4F SetMember", "50 Increment", "51 Decrement",
            "52 CallMethod", "53 NewMethod", "54 InstanceOf", "55 Enumerate2", "60 BitAnd", "61 BitOr",
            "62 BitXor", "63 BitLShift", "64 BitRShift", "65 BitURShift", "66 StrictEquals", "67 Greater",
            "68 StringGreater", "69 Extends", "81 GotoFrame", "83 GetURL", "87 StoreRegister", "88 ConstantPool",
            "8A WaitForFrame", "8B SetTarget", "8C GoToLabel", "8D WaitForFrame2", "8E DefineFunction2",
            "8F Try", "94 With", "96 Push", "99 Jump", "9A GetURL2", "9B DefineFunction", "9D If", "9E Call",
            "9F GotoFrame2"};
        for (String s : n) NAMES.put(Integer.parseInt(s.substring(0, 2), 16), s.substring(3));
    }

    // Disassembles actions in [p, end); returns the end position.
    static int actions(int p, int end, String ind) {
        List<String> pool = new ArrayList<>();
        while (p < end) {
            int at = p;
            int code = u8(p++);
            int len = 0;
            if (code >= 0x80) { len = u16(p); p += 2; }
            int a = p;
            String name = NAMES.getOrDefault(code, String.format("Unknown%02X", code));
            StringBuilder sb = new StringBuilder();
            sb.append(String.format("%s%06X: %s", ind, at, name));
            switch (code) {
                case 0x88: {
                    int c = u16(a); a += 2;
                    pool.clear();
                    for (int i = 0; i < c; i++) { pool.add(cstr(a)); a = cstrEnd(a); }
                    sb.append(" ").append(c);
                    for (int i = 0; i < c; i++) sb.append(String.format("\n%s        c%d=%s", ind, i, q(pool.get(i))));
                    break;
                }
                case 0x96: {
                    int e = a + len;
                    while (a < e) {
                        int t = u8(a++);
                        sb.append(' ');
                        switch (t) {
                            case 0: sb.append(q(cstr(a))); a = cstrEnd(a); break;
                            case 1: sb.append(Float.intBitsToFloat(u32(a))).append('f'); a += 4; break;
                            case 2: sb.append("null"); break;
                            case 3: sb.append("undefined"); break;
                            case 4: sb.append("r").append(u8(a++)); break;
                            case 5: sb.append(u8(a++) != 0); break;
                            case 6: { long hi = u32(a) & 0xFFFFFFFFL, lo = u32(a + 4) & 0xFFFFFFFFL; sb.append(Double.longBitsToDouble((hi << 32) | lo)); a += 8; break; }
                            case 7: sb.append(u32(a)); a += 4; break;
                            case 8: { int i = u8(a++); sb.append(i < pool.size() ? q(pool.get(i)) : "c" + i).append("{c").append(i).append('}'); break; }
                            case 9: { int i = u16(a); a += 2; sb.append(i < pool.size() ? q(pool.get(i)) : "c" + i).append("{C").append(i).append('}'); break; }
                            default: sb.append("?type").append(t); a = e; break;
                        }
                        sb.append(',');
                    }
                    break;
                }
                case 0x99: case 0x9D: {
                    int off = (short) u16(a);
                    sb.append(String.format(" -> %06X", p + len + off));
                    break;
                }
                case 0x87: sb.append(" r").append(u8(a)); break;
                case 0x81: sb.append(" ").append(u16(a)); break;
                case 0x8B: case 0x8C: sb.append(" ").append(q(cstr(a))); break;
                case 0x83: sb.append(" ").append(q(cstr(a))).append(" ").append(q(cstr(cstrEnd(a)))); break;
                case 0x9B: {
                    String fn = cstr(a); a = cstrEnd(a);
                    int np = u16(a); a += 2;
                    sb.append(" ").append(fn).append("(");
                    for (int i = 0; i < np; i++) { sb.append(i > 0 ? ", " : "").append(cstr(a)); a = cstrEnd(a); }
                    int size = u16(a);
                    sb.append(String.format(") body %d bytes -> ends %06X", size, p + len + size));
                    break;
                }
                case 0x8E: {
                    String fn = cstr(a); a = cstrEnd(a);
                    int np = u16(a); a += 2;
                    int regs = u8(a++);
                    int flags = u16(a); a += 2;
                    sb.append(" ").append(fn).append("(");
                    for (int i = 0; i < np; i++) {
                        int r = u8(a++);
                        sb.append(i > 0 ? ", " : "").append(cstr(a)).append(r != 0 ? "=r" + r : ""); a = cstrEnd(a);
                    }
                    int size = u16(a);
                    sb.append(String.format(") regs %d flags %04X body %d bytes -> ends %06X", regs, flags, size, p + len + size));
                    break;
                }
                case 0x94: sb.append(String.format(" body %d bytes", u16(a))); break;
                case 0x9A: sb.append(" ").append(u8(a)); break;
                case 0x9F: sb.append(" flags ").append(u8(a)); break;
                default: break;
            }
            out.println(sb);
            p += len;
        }
        return p;
    }

    static int rectEnd(int p) {
        int nbits = u8(p) >> 3;
        int bits = 5 + 4 * nbits;
        return p + (bits + 7) / 8;
    }

    static int matrixEnd(int p) {
        int bit = 0;
        java.util.function.IntUnaryOperator rd = null;
        long pos = (long) p * 8;
        // has scale
        int hs = bitAt(pos++);
        if (hs != 0) { int n = bits(pos, 5); pos += 5 + 2L * n; }
        int hr = bitAt(pos++);
        if (hr != 0) { int n = bits(pos, 5); pos += 5 + 2L * n; }
        int n = bits(pos, 5); pos += 5 + 2L * n;
        return (int) ((pos + 7) / 8);
    }
    static int bitAt(long pos) { return (u8((int) (pos >> 3)) >> (7 - (int) (pos & 7))) & 1; }
    static int bits(long pos, int n) { int v = 0; for (int i = 0; i < n; i++) v = (v << 1) | bitAt(pos + i); return v; }
    static int cxformAEnd(int p) {
        long pos = (long) p * 8;
        int ha = bitAt(pos), hm = bitAt(pos + 1);
        int n = bits(pos + 2, 4);
        pos += 6 + (long) n * 4 * (ha + hm);
        return (int) ((pos + 7) / 8);
    }

    static void tags(int p, int end, String ind, int swfVersion) {
        while (p < end) {
            int at = p;
            int h = u16(p); p += 2;
            int code = h >> 6, len = h & 0x3F;
            if (len == 0x3F) { len = u32(p); p += 4; }
            int body = p;
            p += len;
            switch (code) {
                case 0: out.printf("%s%06X: End%n", ind, at); return;
                case 1: out.printf("%s%06X: ShowFrame%n", ind, at); break;
                case 12: out.printf("%s%06X: DoAction (%d bytes)%n", ind, at, len); actions(body, body + len, ind + "  "); break;
                case 59: out.printf("%s%06X: DoInitAction sprite %d (%d bytes)%n", ind, at, u16(body), len); actions(body + 2, body + len, ind + "  "); break;
                case 39: out.printf("%s%06X: DefineSprite %d frames %d%n", ind, at, u16(body), u16(body + 2)); tags(body + 4, body + len, ind + "  ", swfVersion); break;
                case 43: out.printf("%s%06X: FrameLabel %s%n", ind, at, q(cstr(body))); break;
                case 56: case 57: {
                    int a = body;
                    if (code == 57) { out.printf("%s%06X: ImportAssets from %s%n", ind, at, q(cstr(a))); a = cstrEnd(a); }
                    else out.printf("%s%06X: ExportAssets%n", ind, at);
                    int c = u16(a); a += 2;
                    for (int i = 0; i < c; i++) { int id = u16(a); a += 2; out.printf("%s    %d = %s%n", ind, id, q(cstr(a))); a = cstrEnd(a); }
                    break;
                }
                case 26: {
                    int f = u8(body), a = body + 1;
                    int depth = u16(a); a += 2;
                    int ch = -1;
                    String name = null;
                    if ((f & 0x02) != 0) { ch = u16(a); a += 2; }
                    if ((f & 0x04) != 0) a = matrixEnd(a);
                    if ((f & 0x08) != 0) a = cxformAEnd(a);
                    if ((f & 0x10) != 0) a += 2;
                    if ((f & 0x20) != 0) { name = cstr(a); a = cstrEnd(a); }
                    if ((f & 0x40) != 0) a += 2;
                    out.printf("%s%06X: PlaceObject2 depth %d char %d%s%n", ind, at, depth, ch, name != null ? " name " + q(name) : "");
                    if ((f & 0x80) != 0) {
                        a += 2;  // reserved
                        a += swfVersion >= 6 ? 4 : 2;  // all event flags
                        while (true) {
                            int ev = swfVersion >= 6 ? u32(a) : u16(a);
                            a += swfVersion >= 6 ? 4 : 2;
                            if (ev == 0) break;
                            int size = u32(a); a += 4;
                            int e = a + size;
                            if ((ev & 0x00020000) != 0) a++;  // key code
                            out.printf("%s  onClipEvent %08X%n", ind, ev);
                            actions(a, e, ind + "    ");
                            a = e;
                        }
                    }
                    break;
                }
                case 34: {
                    int a = body + 3;
                    int off = u16(a);
                    out.printf("%s%06X: DefineButton2 %d%n", ind, at, u16(body));
                    if (off != 0) {
                        a += off;
                        while (true) {
                            int next = u16(a);
                            int cond = u16(a + 2);
                            int e = next != 0 ? a + next : body + len;
                            out.printf("%s  on %04X%n", ind, cond);
                            actions(a + 4, e, ind + "    ");
                            if (next == 0) break;
                            a = e;
                        }
                    }
                    break;
                }
                case 37: {
                    int id = u16(body);
                    int a = rectEnd(body + 2);
                    int f1 = u8(a), f2 = u8(a + 1);
                    a += 2;
                    if ((f2 & 0x01) != 0) a += 4;  // font id + height
                    if ((f2 & 0x80) != 0) a = cstrEnd(a);  // font class (v9+)
                    if ((f1 & 0x04) != 0) a += 4;  // colour
                    if ((f1 & 0x02) != 0) a += 2;  // max length
                    if ((f2 & 0x20) != 0) a += 9;  // layout
                    String var = cstr(a); a = cstrEnd(a);
                    String text = (f1 & 0x80) != 0 ? cstr(a) : "";
                    out.printf("%s%06X: DefineEditText %d var %s text %s%n", ind, at, id, q(var), q(text));
                    break;
                }
                default: out.printf("%s%06X: tag %d (%d bytes)%n", ind, at, code, len); break;
            }
        }
    }

    public static void main(String[] args) throws Exception {
        d = Files.readAllBytes(Paths.get(args[0]));
        String sig = new String(d, 0, 3, "ISO-8859-1");
        int ver = u8(3);
        if (sig.equals("CWS") || sig.equals("CFX")) {
            Inflater inf = new Inflater();
            inf.setInput(d, 8, d.length - 8);
            byte[] o = new byte[u32(4)];
            System.arraycopy(d, 0, o, 0, 8);
            inf.inflate(o, 8, o.length - 8);
            d = o;
            out.println("(compressed; offsets are in the inflated file)");
        }
        out.printf("%s version %d length %d%n", sig, ver, u32(4));
        int p = rectEnd(8) + 4;
        tags(p, d.length, "", ver);
    }
}
