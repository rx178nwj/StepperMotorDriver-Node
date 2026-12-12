/*
 * position.c の純粋な計算関数のホスト単体テスト（要求仕様 6 章 試験 23・25 のうちホストで検証できるもの）。
 * 期待値は requirements.md 3.10 節（FR-POS-05・06）から決める。ビルドと実行は run_tests.sh / run_tests.ps1。
 */
#include "position.h"
#include <math.h>
#include <stdio.h>

/* ---------------------------------------------------------------- 検査用マクロ */

static int g_checks;
static int g_fail;

#define CHECK(cond) \
    do { \
        g_checks++; \
        if (!(cond)) { \
            g_fail++; \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

#define RUN(fn) \
    do { \
        int before_ = g_fail; \
        fn(); \
        printf("%s %s\n", (g_fail == before_) ? "PASS" : "FAIL", #fn); \
    } while (0)

/* ---------------------------------------------------------------- FR-POS-05: a と SHAFT_ANGLE */

/* a = ((RAW − OFFSET + 2048) & 0x0FFF) − 2048（符号付き、−2048〜+2047） */
static void test_axis_count(void)
{
    CHECK(position_axis_count(100, 100) == 0);       /* RAW = OFFSET */
    CHECK(position_axis_count(101, 100) == 1);
    CHECK(position_axis_count(100, 101) == -1);      /* 原点から負方向 */
    CHECK(position_axis_count(100, 200) == -100);
    CHECK(position_axis_count(0, 4095) == 1);        /* ゼロ跨ぎ（正方向） */
    CHECK(position_axis_count(4095, 0) == -1);       /* ゼロ跨ぎ（負方向） */
    CHECK(position_axis_count(0, 0) == 0);
    CHECK(position_axis_count(0, 1) == -1);
    CHECK(position_axis_count(4095, 4095) == 0);
    /* 境界: +2047 が正の最大、−2048 が負の最小（折り返しは原点の反対側） */
    CHECK(position_axis_count(2047, 0) == 2047);
    CHECK(position_axis_count(2048, 0) == -2048);
    CHECK(position_axis_count(2049, 0) == -2047);
    CHECK(position_axis_count(0, 2048) == -2048);
    CHECK(position_axis_count(2047, 2048) == -1);
    CHECK(position_axis_count(2048, 2048) == 0);
    CHECK(position_axis_count(1000 + 2047, 1000) == 2047);
    CHECK(position_axis_count(1000 + 2048, 1000) == -2048);
    CHECK(position_axis_count(1000 - 2048 + 4096, 1000) == -2048);

    /* RAW × OFFSET の広い範囲を参照式と照合。結果は常に −2048〜+2047 */
    int bad = 0;
    for (int raw = 0; raw < 4096; raw += 7) {
        for (int off = 0; off < 4096; off += 5) {
            int d = (raw - off) % 4096;
            if (d < 0) d += 4096;                 /* 0〜4095 */
            int ref = d >= 2048 ? d - 4096 : d;
            int16_t a = position_axis_count((uint16_t)raw, (uint16_t)off);
            if (a != ref || a < -2048 || a > 2047) bad++;
        }
    }
    CHECK(bad == 0);
}

/* SHAFT_ANGLE = a × 36000 / 4096（四捨五入、−18000〜+17999）、無効は 0x8000 */
static void test_shaft_angle(void)
{
    CHECK(position_shaft_angle(0, 0) == 0);
    CHECK(position_shaft_angle(1234, 1234) == 0);        /* RAW = OFFSET */
    CHECK(position_shaft_angle(0, 1) == -9);             /* a=-1: -8.789 → -9 */
    CHECK(position_shaft_angle(4095, 0) == -9);
    CHECK(position_shaft_angle(1024, 0) == 9000);        /* +90° */
    CHECK(position_shaft_angle(3072, 0) == -9000);       /* −90° */
    CHECK(position_shaft_angle(2047, 0) == 17991);       /* 17991.2 → 17991 */
    CHECK(position_shaft_angle(2048, 0) == -18000);      /* −180° */
    CHECK(position_shaft_angle(2049, 0) == -17991);
    CHECK(position_shaft_angle(0, 2048) == -18000);
    CHECK(position_shaft_angle(1, 0) == 9);              /* 8.789 → 9 */
    CHECK(position_shaft_angle(455, 0) == 3999);         /* 3998.8 → 3999 */
    /* 四捨五入の境目（半分は切り上げ = +∞ 方向）: a=64 は 562.5 → 563、a=−64 は −562.5 → −562 */
    CHECK(position_shaft_angle(64, 0) == 563);
    CHECK(position_shaft_angle(192, 0) == 1688);
    CHECK(position_shaft_angle(0, 64) == -562);
    CHECK(position_shaft_angle(63, 0) == 554);           /* 553.71 → 554 */
    CHECK(position_shaft_angle(65, 0) == 571);           /* 571.29 → 571 */
    /* OFFSET 付き */
    CHECK(position_shaft_angle(0, 1024) == -9000);       /* a = −1024 */
    CHECK(position_shaft_angle(100, 4000) == position_shaft_angle(196, 0));   /* a = 196 */
    CHECK(position_shaft_angle(100, 200) == position_shaft_angle(3996, 0));   /* a = −100 */

    /* 全 a（−2048〜+2047）で参照式（倍精度、半分は切り上げ）と一致し、−18000〜+17999 に収まる。OFFSET を変えても同じ */
    static const uint16_t offs[] = {0, 1, 1000, 2048, 4095};
    for (unsigned k = 0; k < sizeof offs / sizeof offs[0]; k++) {
        int bad = 0;
        for (int a = -2048; a < 2048; a++) {
            uint16_t raw = (uint16_t)((a + offs[k]) & 0x0FFF);
            int16_t got = position_shaft_angle(raw, offs[k]);
            int ref = (int)floor((double)a * 36000.0 / 4096.0 + 0.5);
            if (got != ref || got < -18000 || got > 17999) bad++;
        }
        CHECK(bad == 0);
    }

    /* センサ無効（RAW が 12bit の範囲外。position_raw() は無効時 0xFFFF）。無効値 0x8000 は有効値と衝突しない */
    CHECK((uint16_t)position_shaft_angle(0xFFFF, 0) == 0x8000);
    CHECK((uint16_t)position_shaft_angle(0xFFFF, 123) == 0x8000);
    CHECK((uint16_t)position_shaft_angle(4096, 0) == 0x8000);
    int collide = 0;
    for (uint16_t raw = 0; raw < 4096; raw++) {
        if ((uint16_t)position_shaft_angle(raw, 0) == 0x8000 || (uint16_t)position_shaft_angle(raw, 777) == 0x8000) collide++;
    }
    CHECK(collide == 0);
    CHECK(position_shaft_angle(4095, 0) == -9);          /* 旧無効値 0xFFFF = −0.01° ではない（−9 = −0.09°） */
}

/* ---------------------------------------------------------------- FR-POS-06: SYNC_POSITION */

/* position_sync_steps の呼び出し。成功なら結果、失敗（N が INT32_MAX 超）なら INT64_MIN */
#define S_FAIL INT64_MIN
static int64_t S(int16_t a, uint16_t gear, uint16_t spr, uint8_t ms)
{
    int32_t out = -12345;
    if (!position_sync_steps(a, gear, spr, ms, &out)) {
        return out == -12345 ? S_FAIL : S_FAIL + 1;   /* 失敗時は *out を変えない */
    }
    return out;
}

/* 参照式。|a| × N ≤ 約 8.6e15 < 2^53 なので倍精度で正確（4096 での除算も正確）。
 * 結果は符号付き（半分は +∞ 方向へ切り上げ）、N が INT32_MAX 超なら S_FAIL */
static int64_t sync_ref(int a, uint32_t gear, uint32_t spr, uint32_t ms)
{
    double total = (double)gear * spr * ms;
    if (total > 2147483647.0) return S_FAIL;
    return (int64_t)floor((double)a * total / 4096.0 + 0.5);
}

/* 出力軸 1 回転 = ギヤ × spr × ms ステップ。既知の角度に対する値 */
static void test_sync_steps_known_angles(void)
{
    /* ギヤ 20・STEPS_PER_REV 200・分割 16: 1 回転 64000 */
    CHECK(S(0, 20, 200, 16) == 0);
    CHECK(S(1024, 20, 200, 16) == 16000);    /* +90° */
    CHECK(S(-1024, 20, 200, 16) == -16000);  /* −90° */
    CHECK(S(-2048, 20, 200, 16) == -32000);  /* −180° */
    CHECK(S(2047, 20, 200, 16) == 31984);    /* 64000 × 2047/4096 = 31984.375 */
    CHECK(S(-1, 20, 200, 16) == -16);        /* −15.625 → −16 */
    /* 分割 1・32 */
    CHECK(S(1024, 20, 200, 1) == 1000);
    CHECK(S(-1024, 20, 200, 1) == -1000);
    CHECK(S(-2048, 20, 200, 1) == -2000);
    CHECK(S(1024, 20, 200, 32) == 32000);
    CHECK(S(-2048, 20, 200, 32) == -64000);
    /* ギヤ 40 */
    CHECK(S(1024, 40, 200, 1) == 2000);
    CHECK(S(-1024, 40, 200, 32) == -64000);
    CHECK(S(-2048, 40, 200, 32) == -128000);
    /* ギヤ 1000（上限） */
    CHECK(S(1024, 1000, 200, 1) == 50000);
    CHECK(S(-2048, 1000, 200, 32) == -3200000);
    /* 負の端（a=−2048）と正の端（a=2047） */
    CHECK(S(2047, 20, 200, 1) == 1999);      /* 4000 × 2047/4096 = 1999.02 */
    CHECK(S(2047, 40, 200, 32) == 127938);   /* 256000 × 2047/4096 = 127937.5 → 127938 */
    CHECK(S(-2047, 40, 200, 32) == -127937); /* −127937.5 → −127937（+∞ 方向へ丸める） */
}

static void test_sync_steps_rounding(void)
{
    /* 四捨五入: ギヤ・spr・分割がすべて 1 のとき a/4096 */
    CHECK(S(1, 1, 1, 1) == 0);
    CHECK(S(-1, 1, 1, 1) == 0);
    CHECK(S(2047, 1, 1, 1) == 0);
    CHECK(S(-2048, 1, 1, 1) == 0);   /* −0.5 ちょうど → +∞ 方向へ切り上げで 0 */
    CHECK(S(1024, 1, 2, 1) == 1);    /* 0.5 ちょうど → 切り上げ */
    CHECK(S(1023, 1, 2, 1) == 0);    /* 0.49951 */
    CHECK(S(-1024, 1, 2, 1) == 0);   /* −0.5 ちょうど → +∞ 方向で 0 */
    CHECK(S(-1025, 1, 2, 1) == -1);  /* −0.50049 → −1 */
    /* 全 a（−2048〜+2047）と代表的な組み合わせを参照式と照合 */
    static const uint16_t gears[] = {1, 20, 40, 1000};
    static const uint8_t mss[] = {1, 2, 4, 8, 16, 32};
    int bad = 0;
    for (unsigned g = 0; g < sizeof gears / sizeof gears[0]; g++) {
        for (unsigned m = 0; m < sizeof mss; m++) {
            for (int a = -2048; a < 2048; a++) {
                if (S((int16_t)a, gears[g], 200, mss[m]) != sync_ref(a, gears[g], 200, mss[m])) {
                    bad++;
                }
            }
        }
    }
    CHECK(bad == 0);
}

/* 32bit に収まらない中間値（64bit 計算）。結果が i32 に収まる範囲で確認する */
static void test_sync_steps_64bit_intermediate(void)
{
    /* 2047 × 1000 × 200 × 32 = 13,100,800,000 > 2^32。結果は 3,198,437.5 → 3,198,438（負は −3,198,437.5 → −3,198,437） */
    CHECK(S(2047, 1000, 200, 32) == 3198438);
    CHECK(S(-2047, 1000, 200, 32) == -3198437);
    /* 2047 × 1000 × 1000 × 32 は結果 15,992,187.5 → 15,992,188 */
    CHECK(S(2047, 1000, 1000, 32) == 15992188);
    /* −2048 × 1000 × 65535 × 32 = 4.29e12 > 2^32。結果は −1,048,560,000（i32 に収まる） */
    CHECK(S(-2048, 1000, 65535, 32) == -1048560000);
    CHECK(S(2047, 20, 65535, 1) == sync_ref(2047, 20, 65535, 1));
    CHECK(S(-2048, 1000, 65535, 8) == sync_ref(-2048, 1000, 65535, 8));   /* 約 −2.6 億 */
}

/* FR-POS-06・07: 結果は符号付き（概ね −N/2〜N/2）、N が INT32_MAX 超なら失敗 */
static void test_sync_steps_range(void)
{
    static const struct { uint16_t g, spr; uint8_t ms; } cfgs[] = {
        {1, 200, 1}, {1, 200, 2}, {20, 200, 1}, {20, 200, 16}, {3, 7, 1}, {1, 1, 1}, {1, 2, 1}, {40, 200, 32},
    };
    int bad_range = 0, bad_ref = 0;
    for (unsigned k = 0; k < sizeof cfgs / sizeof cfgs[0]; k++) {
        int64_t n = (int64_t)cfgs[k].g * cfgs[k].spr * cfgs[k].ms;
        for (int a = -2048; a < 2048; a++) {
            int64_t r = S((int16_t)a, cfgs[k].g, cfgs[k].spr, cfgs[k].ms);
            if (r < -(n + 1) / 2 || r > (n + 1) / 2) bad_range++;
            if (r != sync_ref(a, cfgs[k].g, cfgs[k].spr, cfgs[k].ms)) bad_ref++;
        }
    }
    CHECK(bad_range == 0);
    CHECK(bad_ref == 0);

    /* N が INT32_MAX を超える設定は失敗し、*out は変わらない。N=INT32_MAX ちょうどは 2^31−1 が素数で作れないので、
     * 超えない最大側（ギヤ 1024: N = 2,147,450,880）と超える最小側（ギヤ 1025: N = 2,149,548,000 付近）で境界を挟む */
    CHECK(1024u * 65535u * 32u == 2147450880u);
    CHECK(S(2047, 1024, 65535, 32) == sync_ref(2047, 1024, 65535, 32));
    CHECK(S(-2048, 1024, 65535, 32) == -1073725440LL);
    CHECK(1025u * 65535u * 32u > 2147483647u);
    CHECK(S(0, 1025, 65535, 32) == S_FAIL);
    CHECK(S(2047, 1025, 65535, 32) == S_FAIL);
    CHECK(S(-2048, 1025, 65535, 32) == S_FAIL);
    CHECK(S(-1, 65535, 65535, 32) == S_FAIL);
}

int main(void)
{
    RUN(test_axis_count);
    RUN(test_shaft_angle);
    RUN(test_sync_steps_known_angles);
    RUN(test_sync_steps_rounding);
    RUN(test_sync_steps_64bit_intermediate);
    RUN(test_sync_steps_range);

    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
