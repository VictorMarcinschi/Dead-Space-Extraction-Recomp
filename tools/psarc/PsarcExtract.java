// Extracts files from a PlayStation archive (.psarc) whose path contains a filter, into an output
// folder (keep it under gamedata\: the files are the user's game data). Single-file Java:
//   java tools\psarc\PsarcExtract.java <file.psarc> <out dir> <substring filter>
import java.io.*;
import java.nio.*;
import java.nio.channels.FileChannel;
import java.nio.file.*;
import java.util.zip.Inflater;

public class PsarcExtract {
    static FileChannel ch;
    static ByteBuffer toc;
    static int blockSize, bytesPer, sizesAt, entrySize;

    static byte[] entry(int i) throws Exception {
        int e = i * entrySize;
        int blockIndex = toc.getInt(e + 16);
        long size = ((long) (toc.get(e + 20) & 0xFF) << 32) | (toc.getInt(e + 21) & 0xFFFFFFFFL);
        long offset = ((long) (toc.get(e + 25) & 0xFF) << 32) | (toc.getInt(e + 26) & 0xFFFFFFFFL);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        long pos = offset;
        int bi = blockIndex;
        while (out.size() < size) {
            int at = sizesAt + bi * bytesPer;
            int bs = 0;
            for (int k = 0; k < bytesPer; k++) bs = (bs << 8) | (toc.get(at + k) & 0xFF);
            if (bs == 0) bs = blockSize;  // a block stored whole
            ByteBuffer blk = ByteBuffer.allocate(bs);
            ch.read(blk, pos);
            byte[] b = blk.array();
            pos += bs;
            bi++;
            if (bs == blockSize || (b[0] & 0xFF) != 0x78) { out.write(b, 0, (int) Math.min(bs, size - out.size())); continue; }
            Inflater inf = new Inflater();
            inf.setInput(b);
            byte[] buf = new byte[blockSize];
            while (!inf.finished() && !inf.needsInput()) {
                int n = inf.inflate(buf);
                if (n == 0) break;
                out.write(buf, 0, n);
            }
            inf.end();
        }
        return out.toByteArray();
    }

    public static void main(String[] args) throws Exception {
        Path outDir = Paths.get(args[1]);
        String filter = args[2].toLowerCase();
        ch = FileChannel.open(Paths.get(args[0]), StandardOpenOption.READ);
        ByteBuffer hdr = ByteBuffer.allocate(32).order(ByteOrder.BIG_ENDIAN);
        ch.read(hdr, 0);
        hdr.flip();
        if (hdr.getInt() != 0x50534152) throw new IOException("not a PSARC");
        hdr.getInt();
        hdr.getInt();
        int tocLength = hdr.getInt();
        entrySize = hdr.getInt();
        int tocEntries = hdr.getInt();
        blockSize = hdr.getInt();
        toc = ByteBuffer.allocate(tocLength - 32).order(ByteOrder.BIG_ENDIAN);
        ch.read(toc, 32);
        toc.flip();
        bytesPer = blockSize <= 0x10000 ? 2 : blockSize <= 0x1000000 ? 3 : 4;
        sizesAt = tocEntries * entrySize;
        String[] names = new String(entry(0), "UTF-8").split("\n");
        int n = 0;
        for (int i = 0; i < names.length && i + 1 < tocEntries; i++) {
            if (!names[i].toLowerCase().contains(filter)) continue;
            Path dst = outDir.resolve(names[i].replaceFirst("^/+", ""));
            Files.createDirectories(dst.getParent());
            Files.write(dst, entry(i + 1));
            n++;
        }
        System.err.printf("%d files extracted%n", n);
    }
}
