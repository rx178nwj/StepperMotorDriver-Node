/*
 * drv.c のホスト単体テスト（FR-DRV-01 ステップ分割と DMODE、FR-DRV-03・04 電流の DAC コード換算、FR-DRV-05a）。
 * GPIO はスタブのレジスタの実体（BSRR に最後に書いた値を読む）、DAC は書き込み値の記録だけの偽物。
 * 期待値は requirements.md 3.2 節の DMODE 対応表と換算式から決める。
 */
#include "board.h"
#include "config.h"
#include "drv.h"
#include "stm32l4xx_hal.h"
#include <stdio.h>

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

/* ---------------------------------------------------------------- 偽物：DAC・割り込み・app */

DAC_TypeDef g_dac1;
static uint32_t g_dac_value = 0xDEADu;   /* 最後に書いた値 */
static unsigned g_dac_writes;
static unsigned g_dac_started;
static unsigned g_isr_calls;

HAL_StatusTypeDef HAL_DAC_Init(DAC_HandleTypeDef *h) { (void)h; return HAL_OK; }
HAL_StatusTypeDef HAL_DAC_ConfigChannel(DAC_HandleTypeDef *h, DAC_ChannelConfTypeDef *c, uint32_t ch)
{
    (void)h; (void)c; (void)ch;
    return HAL_OK;
}
HAL_StatusTypeDef HAL_DAC_SetValue(DAC_HandleTypeDef *h, uint32_t ch, uint32_t align, uint32_t data)
{
    (void)h; (void)ch; (void)align;
    g_dac_value = data;
    g_dac_writes++;
    return HAL_OK;
}
HAL_StatusTypeDef HAL_DAC_Start(DAC_HandleTypeDef *h, uint32_t ch) { (void)h; (void)ch; g_dac_started++; return HAL_OK; }

void app_on_driver_fault_isr(drv_fault_t fault) { (void)fault; g_isr_calls++; }

/* ---------------------------------------------------------------- DMODE（FR-DRV-01、3.2 節の表） */

#define D0 DRV_DMODE0_PIN
#define D1 DRV_DMODE1_PIN
#define D2 DRV_DMODE2_PIN
#define DALL (D0 | D1 | D2)

/* 表の H の DMODE を立てた BSRR の値（立てる側は下位 16 ビット、下ろす側は上位 16 ビット） */
static uint32_t bsrr_for(uint32_t high)
{
    return high | ((DALL & ~high) << 16);
}

static void test_dmode_table(void)
{
    static const struct { uint8_t ms; uint32_t high; } t[] = {
        {1,  D2},             /* 1/1:  L L H */
        {2,  D1},             /* 1/2 (a): L H L */
        {4,  D1 | D2},        /* 1/4:  L H H */
        {8,  D0 | D2},        /* 1/8:  H L H */
        {16, D0 | D1},        /* 1/16: H H L */
        {32, D0 | D1 | D2},   /* 1/32: H H H */
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        drv_standby();
        CHECK(!drv_is_awake());
        CHECK(drv_microstep_valid(t[i].ms));
        g_gpiob.BSRR = 0;
        drv_wake(t[i].ms);
        CHECK(drv_is_awake());
        CHECK(g_gpiob.BSRR == bsrr_for(t[i].high));
    }
}

/* 3 ビットは 1 回の書き込みで変える（途中で 000 = スタンバイを経由しない）。起床中の再設定は分割の変更のみ */
static void test_dmode_change_while_awake(void)
{
    drv_standby();
    drv_wake(16);
    g_gpiob.BSRR = 0;
    drv_wake(1);
    CHECK(drv_is_awake());
    CHECK(g_gpiob.BSRR == bsrr_for(D2));
    drv_wake(32);
    CHECK(g_gpiob.BSRR == bsrr_for(D0 | D1 | D2));
}

static void test_standby_dmode_000(void)
{
    drv_wake(16);
    drv_standby();
    CHECK(!drv_is_awake());
    CHECK(g_gpiob.BSRR == (DALL << 16));      /* DMODE=000 */
}

/* 1/2/4/8/16/32 以外は選べない（DMODE を変えない） */
static void test_invalid_microstep(void)
{
    static const uint8_t bad[] = {0, 3, 5, 6, 7, 12, 24, 31, 33, 64, 128, 255};
    drv_standby();
    for (unsigned i = 0; i < sizeof bad; i++) {
        CHECK(!drv_microstep_valid(bad[i]));
        g_gpiob.BSRR = 0x1234u;
        drv_wake(bad[i]);
        CHECK(!drv_is_awake());
        CHECK(g_gpiob.BSRR == 0x1234u);       /* 書き込まない */
    }
}

/* ---------------------------------------------------------------- 電流 → DAC コード（FR-DRV-03・04） */

/* code = round(I / 1.25 / VDDA × 4095)（0.5 を足して切り捨て）、範囲は 0〜4095 */
static uint32_t expect_code(double ma, double vdda_mv)
{
    double c = ma / 1.25 / vdda_mv * 4095.0 + 0.5;
    return c > 4095.0 ? 4095u : (uint32_t)c;
}

static void test_current_to_dac_code(void)
{
    static const uint16_t mas[] = {250, 251, 500, 750, 1000, 1250, 1500, 2000, 2500, 2999, 3000};
    static const uint32_t vddas[] = {3300, 3000, 3600};
    for (unsigned v = 0; v < sizeof vddas / sizeof vddas[0]; v++) {
        for (unsigned i = 0; i < sizeof mas / sizeof mas[0]; i++) {
            drv_set_current_ma(mas[i], vddas[v]);
            CHECK(g_dac_value == expect_code(mas[i], (double)vddas[v]));
        }
    }
    /* 代表値（手計算）: 1000 mA = 800 mV → 800/3300×4095 = 992.7 → 993 */
    drv_set_current_ma(1000, 3300);
    CHECK(g_dac_value == 993);
    drv_set_current_ma(250, 3300);            /* 200 mV → 248.2 → 248 */
    CHECK(g_dac_value == 248);
    drv_set_current_ma(3000, 3300);           /* 2400 mV → 2978.2 → 2978 */
    CHECK(g_dac_value == 2978);
    drv_set_current_ma(3000, 3000);           /* 2400/3000×4095 = 3276 */
    CHECK(g_dac_value == 3276);
}

/* 範囲は 250〜3000 mA に制限する */
static void test_current_clamp(void)
{
    drv_set_current_ma(250, 3300);
    uint32_t lo = g_dac_value;
    drv_set_current_ma(3000, 3300);
    uint32_t hi = g_dac_value;
    static const uint16_t below[] = {0, 1, 100, 249};
    for (unsigned i = 0; i < sizeof below / sizeof below[0]; i++) {
        drv_set_current_ma(below[i], 3300);
        CHECK(g_dac_value == lo);
    }
    static const uint16_t above[] = {3001, 3500, 5000, 65535};
    for (unsigned i = 0; i < sizeof above / sizeof above[0]; i++) {
        drv_set_current_ma(above[i], 3300);
        CHECK(g_dac_value == hi);
    }
    /* コードは 12 ビットを超えない（VDDA が低くて換算が 4095 を超える場合） */
    drv_set_current_ma(3000, 1800);
    CHECK(g_dac_value == 4095);
}

/* ---------------------------------------------------------------- DAC は止めない（FR-DRV-05a、FR-SYS-02） */

static void test_init_safe_state_and_dac_min(void)
{
    g_dac_started = 0;
    g_gpioa.BSRR = 0;
    g_gpiob.BSRR = 0;
    drv_wake(16);
    drv_init();
    CHECK(g_dac_started == 1u);               /* DAC を開始し、止めない */
    CHECK(g_dac_value == 0);                  /* 初期は最小出力（コード 0） */
    CHECK(!drv_is_awake());                   /* スタンバイ */
    CHECK(g_gpiob.BSRR == (DALL << 16));      /* DMODE=000 */
    CHECK(g_gpioa.BSRR == ((uint32_t)DRV_EN_PIN << 16));   /* EN=Low */

    drv_set_current_ma(1000, 3300);
    CHECK(g_dac_value != 0);
    drv_set_current_min();                    /* 不要時は最小出力（コード 0） */
    CHECK(g_dac_value == 0);
}

/* ---------------------------------------------------------------- LO1/LO2 の異常判定（FR-MON-05） */

static void test_read_fault_decode(void)
{
    /* LO1=H, LO2=L: 負荷オープン、LO1=L, LO2=H: 過電流、両方 L: 過熱、両方 H: 異常なし */
    g_gpioa.IDR = DRV_LO1_PIN | DRV_LO2_PIN;
    CHECK(drv_read_fault() == DRV_FAULT_NONE);
    g_gpioa.IDR = DRV_LO1_PIN;
    CHECK(drv_read_fault() == DRV_FAULT_OPD);
    g_gpioa.IDR = DRV_LO2_PIN;
    CHECK(drv_read_fault() == DRV_FAULT_ISD);
    g_gpioa.IDR = 0;
    CHECK(drv_read_fault() == DRV_FAULT_TSD);
}

/* 割り込みは起床中かつアーム済みのときだけ app へ通知する（VM 不在・スタンバイ中の LO は無視。FR-MON-05） */
static void test_lo_interrupt_gating(void)
{
    g_gpioa.IDR = 0;                          /* 両方 L = 過熱 */
    drv_standby();
    g_isr_calls = 0;

    HAL_GPIO_EXTI_Callback(DRV_LO1_PIN);      /* スタンバイ中は無視 */
    CHECK(g_isr_calls == 0u);

    drv_wake(16);
    HAL_GPIO_EXTI_Callback(DRV_LO1_PIN);      /* アームされていない */
    CHECK(g_isr_calls == 0u);

    drv_fault_irq_arm(true);
    HAL_GPIO_EXTI_Callback(DRV_LO1_PIN);
    CHECK(g_isr_calls == 1u);
    HAL_GPIO_EXTI_Callback(DRV_LO2_PIN);
    CHECK(g_isr_calls == 2u);
    g_gpioa.IDR = DRV_LO1_PIN | DRV_LO2_PIN;  /* 異常なしなら通知しない */
    HAL_GPIO_EXTI_Callback(DRV_LO1_PIN);
    CHECK(g_isr_calls == 2u);

    drv_standby();                            /* スタンバイでアーム解除 */
    g_gpioa.IDR = 0;
    HAL_GPIO_EXTI_Callback(DRV_LO1_PIN);
    CHECK(g_isr_calls == 2u);
}

int main(void)
{
    printf("test_drv: drv.c host tests\n");
    RUN(test_dmode_table);
    RUN(test_dmode_change_while_awake);
    RUN(test_standby_dmode_000);
    RUN(test_invalid_microstep);
    RUN(test_current_to_dac_code);
    RUN(test_current_clamp);
    RUN(test_init_safe_state_and_dac_min);
    RUN(test_read_fault_decode);
    RUN(test_lo_interrupt_gating);

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
