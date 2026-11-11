# Start-up for the raw SPU test program: stack at the top of LS, call raw_main,
# then "stop 0x2001" (the host checks the stop code in SPU_Status).
    .text
    .global _start
_start:
    ila     $1, 0x3FF00
    il      $2, 0
    stqd    $2, 0($1)
    brsl    $0, raw_main
    stop    0x2001
