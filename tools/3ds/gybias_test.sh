#!/bin/sh
# Host check of the gyro rest-offset rule in port/platform/3ds/plat_3ds.c (block GYBIAS-BEGIN..END).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
{ echo '#include <math.h>'; echo '#include <stdio.h>'; echo '#include <assert.h>'; echo 'static float g_gy_bias[3];'
  sed -n '/GYBIAS-BEGIN/,/GYBIAS-END/p' "$ROOT/port/platform/3ds/plat_3ds.c"
  cat <<'C'
int main(void)
{
    const float coef = 0.06957f;                 /* the console's value */
    float raw[3];
    int t, k;
    /* 1: the console moves at the start (the owner's case: about -27 dps), then rests with a true offset of -1.2 dps and 0.5 dps of noise */
    for (t = 0; t < 100; t++) { raw[0] = (-27.0f + (t % 7)) / coef; raw[1] = 30.0f / coef; raw[2] = 0; gyro_bias(raw, coef); }
    assert(fabsf(g_gy_bias[0] * coef) < 0.01f);  /* nothing learned while moving */
    for (t = 0; t < 600; t++) { for (k = 0; k < 3; k++) raw[k] = (-1.2f + 0.5f * ((t * 7 + k) % 3 - 1)) / coef; gyro_bias(raw, coef); }
    for (k = 0; k < 3; k++) assert(fabsf(g_gy_bias[k] * coef + 1.2f) < 0.3f);
    /* 2: a steady pan at 12 dps with 4 dps of hand wobble must not be learned as offset */
    for (t = 0; t < 600; t++) { raw[0] = -1.2f / coef; raw[1] = (12.0f + 4.0f * sinf(t * 0.5f)) / coef; raw[2] = -1.2f / coef; gyro_bias(raw, coef); }
    assert(fabsf(g_gy_bias[1] * coef + 1.2f) < 0.3f);
    /* 3: a fast turn (60 dps) is never learned */
    for (t = 0; t < 600; t++) { raw[0] = 60.0f / coef; raw[1] = raw[2] = 0; gyro_bias(raw, coef); }
    assert(fabsf(g_gy_bias[0] * coef + 1.2f) < 0.3f);
    printf("gybias_test: PASS (bias %.2f %.2f %.2f dps)\n", g_gy_bias[0] * coef, g_gy_bias[1] * coef, g_gy_bias[2] * coef);
    return 0;
}
C
} > "$T/t.c"
cc -O1 -Wall -o "$T/t" "$T/t.c" -lm && "$T/t"
