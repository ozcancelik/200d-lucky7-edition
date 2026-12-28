/* clang -O2 -fsanitize=undefined -o t test_stabilize.c ; t FILE : motion and shift per record
 * (32 bytes of header and 256 words from 0xd0051800 for every frame)
 * t -m : reads "dx dy" (1/128 px) lines instead */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../modules/crop200d/stabilize.h"
int main(int n, char **a)
{
    struct stab_axis ax = {0}, ay = {0}; struct stab_motion m = {0}; struct stab_state st = {0};
    uint32_t r[264]; FILE *f = strcmp(a[1], "-m") ? fopen(a[1], "rb") : 0;
    while (f ? fread(r, 4, 264, f) == 264 : scanf("%d %d", &m.x, &m.y) == 2)
    {
        if (f) m = stab_measure(r + 8, &st);
        int sx = stab_step(&ax, m.x, STAB_LIMIT_X), sy = stab_step(&ay, m.y, STAB_LIMIT_Y);
        printf("%d %d %d %d %d\n", m.x, m.y, m.weight, sx, sy);   /* the shift is for the record before this one */
    }
}
