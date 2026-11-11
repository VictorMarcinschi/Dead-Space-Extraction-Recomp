# Minimal SPU start-up for interpreter tests: stack below the output buffer,
# call test_main(out = 0x30000), then "stop 0x3FFF" with the word count in $3.
    .text
    .global _start
_start:
    ila     $1, 0x2FF00
    il      $2, 0
    stqd    $2, 0($1)
    ila     $3, 0x30000
    brsl    $0, test_main
    stop    0x3FFF
