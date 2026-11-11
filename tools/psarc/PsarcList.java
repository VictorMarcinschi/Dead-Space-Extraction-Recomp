// Lists the files in a PlayStation archive (.psarc) from its manifest (entry 0: the newline-separated
// path list). Read-only; prints paths only (no file data). Single-file Java:
//   java tools\psarc\PsarcList.java <file.psarc> [<substring filter>]
import java.io.*;
import java.nio.*;
import java.nio.channels.FileChannel;
import java.nio.file.*;
import java.util.zip.Inflater;

public class PsarcList {
    public static void main(String[] args) throws Exception {
        Path p = Paths.get(args[0]);
        String filter = args.length > 1 ? args[1].toLowerCase() : null;
        try (FileChannel ch = FileChannel.open(p, StandardOpenOption.READ)) {
            ByteBuffer hdr = ByteBuffer.allocate(32).order(ByteOrder.BIG_ENDIAN);
            ch.read(hdr, 0);
            hdr.flip();
            if (hdr.getInt() != 0x50534152) throw new IOException("not a PSARC");
            int verMajor = hdr.getShort(), verMinor = hdr.getShort();
            int compression = hdr.getInt();  // 'zlib' or 'lzma'
            int tocLength = hdr.getInt(), tocEntrySize = hdr.getInt(), tocEntries = hdr.getInt();
            int blockSize = hdr.getInt(), archiveFlags = hdr.getInt();
            System.err.printf("psarc v%d.%d compression %08X entries %d block %d flags %08X toc %d bytes%n",
                verMajor, verMinor, compression, tocEntries, blockSize, archiveFlags, tocLength);
            ByteBuffer toc = ByteBuffer.allocate(tocLength - 32).order(ByteOrder.BIG_ENDIAN);
            ch.read(toc, 32);
            toc.flip();
            // entry 0: 16-byte MD5, u32 block index, u40 uncompressed size, u40 offset
            toc.position(16);
            int blockIndex = toc.getInt();
            long size = ((long) (toc.get() & 0xFF) << 32) | (toc.getInt() & 0xFFFFFFFFL);
            long offset = ((long) (toc.get() & 0xFF) << 32) | (toc.getInt() & 0xFFFFFFFFL);
            // block sizes follow the entries: 2, 3 or 4 bytes each depending on blockSize
            int bytesPer = blockSize <= 0x10000 ? 2 : blockSize <= 0x1000000 ? 3 : 4;
            int sizesAt = tocEntries * tocEntrySize;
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
            String[] names = out.toString("UTF-8").split("\n");
            int shown = 0;
            for (String n : names) {
                if (filter == null || n.toLowerCase().contains(filter)) { System.out.println(n); shown++; }
            }
            System.err.printf("%d names, %d shown%n", names.length, shown);
        }
    }
}
