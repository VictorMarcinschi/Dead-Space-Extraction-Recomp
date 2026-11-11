// Mean brightness of the brightest pixels in named rectangles of screenshots: tells which menu entry is
// highlighted (white) or not (grey) in a series of headless screenshots, without looking at each one.
//   java tools\shots\RegionBrightness.java <name=x,y,w,h>... -- <png>...
// Prints one line per image: <file> <name>=<mean of the top 5 % luma> ...
import java.awt.image.BufferedImage;
import java.io.File;
import java.util.*;
import javax.imageio.ImageIO;

public class RegionBrightness {
    public static void main(String[] a) throws Exception {
        List<String[]> regions = new ArrayList<>();
        int i = 0;
        for (; i < a.length && !a[i].equals("--"); i++) regions.add(a[i].split("[=,]"));
        for (i++; i < a.length; i++) {
            BufferedImage img = ImageIO.read(new File(a[i]));
            StringBuilder sb = new StringBuilder(new File(a[i]).getName());
            for (String[] r : regions) {
                int x0 = Integer.parseInt(r[1]), y0 = Integer.parseInt(r[2]), w = Integer.parseInt(r[3]), h = Integer.parseInt(r[4]);
                int[] l = new int[w * h];
                int n = 0;
                for (int y = y0; y < y0 + h; y++)
                    for (int x = x0; x < x0 + w; x++) {
                        int p = img.getRGB(x, y);
                        l[n++] = (((p >> 16) & 255) * 299 + ((p >> 8) & 255) * 587 + (p & 255) * 114) / 1000;
                    }
                Arrays.sort(l);
                long s = 0;
                int top = Math.max(1, n / 20);
                for (int k = n - top; k < n; k++) s += l[k];
                sb.append(String.format(" %s=%d", r[0], s / top));
            }
            System.out.println(sb);
        }
    }
}
