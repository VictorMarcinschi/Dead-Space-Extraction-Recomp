import java.awt.image.BufferedImage;
import java.io.*;
import java.nio.*;
import java.nio.channels.FileChannel;
import java.nio.file.*;
import javax.imageio.ImageIO;

// CaptureImage: guest memory of an rfom RSX capture (.rfc) as a PNG, after all the capture's memory chunks
// (the frame's start contents plus every write recorded during it), read as big-endian A8R8G8B8 rows.
//   java CaptureImage.java <frame.rfc> <hex address> <width> <height> <pitch bytes> <out.png> [--x2|--alpha|--f32] [--flip <n>]
// --x2: the surface is 2x horizontally antialiased (two samples per pixel side by side): keeps the left sample.
// Output is game data: keep it in gamedata/.
public class CaptureImage {
    public static void main(String[] a) throws Exception {
        final long addr = Long.parseLong(a[1].replaceFirst("^0[xX]", ""), 16);
        final int w = Integer.parseInt(a[2]), h = Integer.parseInt(a[3]), pitch = Integer.parseInt(a[4]);
        final boolean x2 = a.length > 6 && a[6].equals("--x2");
        final long size = (long) pitch * h;
        byte[] img = new byte[(int) size];
        try (FileChannel ch = FileChannel.open(Path.of(a[0]))) {
            MappedByteBuffer m = ch.map(FileChannel.MapMode.READ_ONLY, 0, ch.size());
            m.order(ByteOrder.LITTLE_ENDIAN);
            byte[] magic = new byte[8];
            m.get(magic);
            if (!new String(magic).equals("RFOMCAP1")) throw new IOException("not an rfom capture");
            m.getInt();  // version
            int stateSize = m.getInt();
            m.position(m.position() + 16 + 8 + stateSize);  // io address / size, control, labels, first flip, start state
            int chunks = 0, flips = 0;
            // --flip <n>: memory as it was at the n-th flip of the capture (a sequence capture: 1 = the first frame's end)
            int stopFlip = 0;
            for (int i = 6; i + 1 < a.length; i++) if (a[i].equals("--flip")) stopFlip = Integer.parseInt(a[i + 1]);
            while (m.remaining() >= 4) {
                int kind = m.getInt();
                if (kind == 1) {  // memory: addr, size, bytes
                    long at = m.getInt() & 0xFFFFFFFFL, n = m.getInt() & 0xFFFFFFFFL;
                    long lo = Math.max(at, addr), hi = Math.min(at + n, addr + size);
                    if (lo < hi) {
                        int p = m.position();
                        m.position(p + (int) (lo - at));
                        m.get(img, (int) (lo - addr), (int) (hi - lo));
                        m.position(p);
                        chunks++;
                    }
                    m.position(m.position() + (int) n);
                } else if (kind == 2) {
                    int reg = m.getInt(); m.getInt();
                    if (reg == 0xFEAC && stopFlip > 0 && ++flips == stopFlip) break;
                } else if (kind == 3) {
                    break;
                } else if (kind == 4) {  // IO map: n pages
                    int n = m.getInt();
                    m.position(m.position() + 8 * n);
                } else throw new IOException("unknown chunk " + kind + " at " + (m.position() - 4));
            }
            System.out.println(chunks + " memory chunks cover the range");
        }
        // --alpha: the A channel as grey; --f32: big-endian floats as grey (min..max printed, mapped to 0..255)
        final boolean alpha = java.util.Arrays.asList(a).contains("--alpha"), f32 = java.util.Arrays.asList(a).contains("--f32");
        float lo = Float.MAX_VALUE, hi = -Float.MAX_VALUE;
        if (f32) {
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    float v = ByteBuffer.wrap(img, y * pitch + 4 * x, 4).order(ByteOrder.BIG_ENDIAN).getFloat();
                    if (Float.isFinite(v)) { lo = Math.min(lo, v); hi = Math.max(hi, v); }
                }
            System.out.println("float range " + lo + " .. " + hi);
        }
        BufferedImage out = new BufferedImage(w, h, BufferedImage.TYPE_INT_RGB);
        long sumA = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int o = y * pitch + (x2 ? 8 * x : 4 * x);
                int rgb;
                if (f32) {
                    float v = ByteBuffer.wrap(img, o, 4).order(ByteOrder.BIG_ENDIAN).getFloat();
                    int g = hi > lo && Float.isFinite(v) ? Math.round(255 * (v - lo) / (hi - lo)) : 0;
                    rgb = g * 0x010101;
                } else if (alpha) {
                    int av = img[o] & 0xFF;
                    sumA += av;
                    rgb = av * 0x010101;
                } else {
                    int r = img[o + 1] & 0xFF, g = img[o + 2] & 0xFF, b = img[o + 3] & 0xFF;
                    rgb = (r << 16) | (g << 8) | b;
                }
                out.setRGB(x, y, rgb);
            }
        if (alpha) System.out.printf("mean alpha %.1f%n", sumA / (double) (w * h));
        ImageIO.write(out, "png", new File(a[5]));
    }
}
