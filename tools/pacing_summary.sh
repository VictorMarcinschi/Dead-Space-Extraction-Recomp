#!/bin/sh
# Summary of an RFOM_PACING_LOG csv for the frames whose draw count lies in [lo, hi] (default 1700-1800: the first
# seconds of Killzone 2's opening): median and p90 of the frame time, of the time the FIFO spent held in the game's
# jump loop (waiting for the next command buffer) and of its own work.   tools/pacing_summary.sh <csv> [lo] [hi]
lo=${2:-1700}; hi=${3:-1800}
awk -F, -v lo=$lo -v hi=$hi 'NR==1 { for (i = 1; i <= NF; i++) col[$i] = i; next }
  $8 >= lo && $8 <= hi { n++; ms[n] = $2; lp[n] = $(col["loop_ms"]); wk[n] = $2 - $(col["loop_ms"]); dr[n] = $(col["draw"]); gs[n] = $(col["gpu_sync"]) }
  function med(a, n, q,   i, j, t, b) { for (i = 1; i <= n; i++) b[i] = a[i]; for (i = 2; i <= n; i++) { t = b[i]; for (j = i - 1; j >= 1 && b[j] > t; j--) b[j + 1] = b[j]; b[j + 1] = t } return b[int((n - 1) * q) + 1] }
  END { if (!n) { print "no frames in range"; exit }
        printf "%d frames: frame ms median %.1f p90 %.1f | held in the jump loop %.1f / %.1f | FIFO work %.1f / %.1f (draw %.1f, gpu sync %.1f)\n",
               n, med(ms, n, 0.5), med(ms, n, 0.9), med(lp, n, 0.5), med(lp, n, 0.9), med(wk, n, 0.5), med(wk, n, 0.9), med(dr, n, 0.5), med(gs, n, 0.5) }' "$1"
