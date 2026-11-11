// Pipeline inventory statistics (userdata/shadercache/pipelines.bin, rsx_d3d12.cpp namespace inventory): how many
// vertex programs, fragment program variants and pipeline states it holds, and how the fragment programs' draw-state
// variants (PsVariant) are distributed. The question it answers: how often would a startup precompile that knows
// only a program's microcode guess the variant the game draws with (Killzone 2, 2026-11-10).
//   java InventoryStats.java <pipelines.bin>
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;

public class InventoryStats {
    public static void main(String[] args) throws IOException {
        ByteBuffer b = ByteBuffer.wrap(Files.readAllBytes(Paths.get(args[0]))).order(ByteOrder.LITTLE_ENDIAN);
        if (b.remaining() < 12) { System.out.println("empty"); return; }
        b.position(8);
        int check = b.getInt();
        int variantSize = check >>> 16;
        System.out.printf("layout: PsVariant %d bytes, pipeline desc %d bytes%n", variantSize, check & 0xFFFF);
        int vs = 0, ps = 0, pso = 0;
        Map<String, Integer> variants = new TreeMap<>();
        Map<Long, Set<String>> perProgram = new HashMap<>();
        Set<Long> defaultLike = new HashSet<>();
        while (b.remaining() >= 13) {
            byte kind = b.get();
            b.getLong();
            int len = b.getInt();
            if (len < 0 || len > b.remaining()) break;
            int end = b.position() + len;
            if (kind == 'V') vs++;
            else if (kind == 'S') pso++;
            else if (kind == 'P' && len > 8 + variantSize) {
                ps++;
                long fp = b.getLong();
                int[] v = new int[variantSize / 4];
                for (int k = 0; k < v.length; k++) v[k] = b.getInt();
                // fp32_out, outputs, depth_export, shadow, cube, volume, glass, rts, rtr
                String s = String.format("fp32 %d outputs %d depth %d shadow %X cube %X volume %X glass %X rts %X rtr %X", v[0], v[1], v[2], v[3], v[4], v[5],
                                         v[6], v.length > 7 ? v[7] : 0, v.length > 8 ? v[8] : 0);
                variants.merge(s, 1, Integer::sum);
                perProgram.computeIfAbsent(fp, k -> new HashSet<>()).add(s);
                if (v[1] == 1 && v[3] == 0 && v[4] == 0 && v[5] == 0) defaultLike.add(fp);
            }
            b.position(end);
        }
        System.out.printf("%d vertex programs, %d fragment program variants of %d programs, %d pipeline states%n", vs, ps, perProgram.size(), pso);
        long multi = perProgram.values().stream().filter(s -> s.size() > 1).count();
        System.out.printf("programs drawn with more than one variant: %d; programs with a one-output, no shadow / cube / volume variant: %d%n", multi,
                          defaultLike.size());
        variants.entrySet().stream().sorted((x, y) -> y.getValue() - x.getValue()).forEach(e -> System.out.printf("%5d  %s%n", e.getValue(), e.getKey()));
    }
}
