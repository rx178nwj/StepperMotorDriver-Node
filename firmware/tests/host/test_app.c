/*
 * app.c のレジスタ処理（app_reg_read / app_reg_write / app_broadcast_command）のホスト単体テスト
 * （要求仕様 3.8 節 FR-COM-06・08 とレジスタ表の注記、FR-NV、試験 9・15）。
 * 期待値は requirements.md から決める。
 * app.c と settings.c は実物。stepper・drv・monitor・position・ui・comm・board は偽物（呼び出しの記録と状態の保持だけ）。
 * Flash は空（保存設定なし）として模擬する。
 * ビルドと実行は run_tests.sh / run_tests.ps1（-fshort-enums は app.c の SYM_ENTRY(state) が 1 バイトを要求するため）。
 */
#include "app.h"
#include "board.h"
#include "config.h"
#include "drv.h"
#include "home.h"
#include "j10.h"
#include "monitor.h"
#include "position.h"
#include "settings.h"
#include "stepper.h"
#include "stm32l4xx_hal.h"
#include "ui.h"
#include "comm.h"
#include <stdio.h>
#include <string.h>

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

/* ---------------------------------------------------------------- 偽物：stepper */

/* 呼び出しの記録（順序を見るため文字で残す） */
static char g_calls[64];
static unsigned g_calls_n;
static int32_t g_to, g_by, g_run, g_setpos_arg;
static bool g_running, g_pending, g_setpos_ok = true;
static int32_t g_pos;
/* 原点・リミットのテスト用:
 *   g_dir      stepper_motion_dir が返す進行方向（パルス出力中のみ有効）
 *   g_sim      true なら、stepper_run で起動待ちになり、stepper_service で出力中へ、stepper_estop で停止へ遷移する
 *              （false の間は g_running・g_pending をテストが直接決める）
 *   g_touched  stepper_set_position が成功した（実物の touched と同じ。自動 SYNC の判断）
 */
static int8_t g_dir, g_pend_dir;
static bool g_sim, g_touched;
static unsigned g_pos_calls, g_speed_calls;

static void log_call(char c)
{
    if (g_calls_n < sizeof g_calls - 1u) {
        g_calls[g_calls_n++] = c;
        g_calls[g_calls_n] = 0;
    }
}

void stepper_init(void) {}
void stepper_set_params(const stepper_params_t *p) { (void)p; }
void stepper_move_to(int32_t t) { g_to = t; log_call('T'); }
void stepper_move_by(int32_t d) { g_by = d; log_call('B'); }
void stepper_run(int32_t s)
{
    g_run = s;
    log_call('R');
    if (g_sim) {
        g_pending = s != 0;
        g_pend_dir = s > 0 ? 1 : -1;
    }
}
void stepper_stop(void) { log_call('S'); }
void stepper_estop(void)
{
    log_call('E');
    if (g_sim) {
        g_running = g_pending = false;
    }
}
bool stepper_service(void)
{
    if (g_sim && g_pending && !g_running) {
        g_running = true;
        g_pending = false;
        g_dir = g_pend_dir;
        return true;
    }
    return false;
}
int8_t stepper_motion_dir(void) { return g_running ? g_dir : 0; }
bool stepper_has_pending(void) { return g_pending; }
bool stepper_is_running(void) { return g_running; }
bool stepper_set_position(int32_t p)
{
    g_setpos_arg = p;
    log_call('P');
    if (!g_setpos_ok) {
        return false;
    }
    g_pos = p;
    g_touched = true;
    return true;
}
bool stepper_at_target(void) { return false; }
bool stepper_touched(void) { return g_touched; }
void stepper_timer_isr(void) {}

/* 読み出しのたびに値が変わる（スナップショットの検査用）。n 回目の呼び出しは pos = 0x01020304 + n × 0x04040404 */
static bool g_vary;
int32_t stepper_position(void)
{
    if (!g_vary) {
        return g_pos;
    }
    return (int32_t)(0x01020304u + (g_pos_calls++) * 0x04040404u);
}

int32_t stepper_speed(void)
{
    if (!g_vary) {
        return 0;
    }
    return (int32_t)(0x11223344u + (g_speed_calls++) * 0x01010101u);
}

/* ---------------------------------------------------------------- 偽物：drv、monitor、position、ui、comm、board */

static bool g_awake;
static bool g_agc;                  /* AGC0/AGC1 の端子レベル（両方同じ。FR-AGC-02） */
static unsigned g_agc_calls;        /* drv_set_agc の呼び出し回数 */
static unsigned g_arm_calls;        /* drv_fault_irq_arm の呼び出し回数 */
static drv_fault_t g_lo_fault;      /* drv_read_fault が返す値 */
/* drv の呼び出し順序（W 起床、Z スタンバイ、N 励磁 ON、D 励磁 OFF、A AGC 両方 High、a AGC 両方 Low） */
static char g_dlog[64];
static unsigned g_dlog_n;
static void dlog(char c)
{
    if (g_dlog_n < sizeof g_dlog - 1u) {
        g_dlog[g_dlog_n++] = c;
        g_dlog[g_dlog_n] = 0;
    }
}
static void dlog_clear(void)
{
    g_dlog_n = 0;
    g_dlog[0] = 0;
}
bool drv_microstep_valid(uint8_t m) { return m == 1u || m == 2u || m == 4u || m == 8u || m == 16u || m == 32u; }
void drv_init(void) {}
void drv_wake(uint8_t m) { (void)m; g_awake = true; dlog('W'); }
void drv_standby(void) { g_awake = false; dlog('Z'); }
bool drv_is_awake(void) { return g_awake; }
void drv_enable(bool on) { dlog(on ? 'N' : 'D'); }
bool drv_is_enabled(void) { return false; }
void drv_set_agc(bool on) { g_agc = on; g_agc_calls++; dlog(on ? 'A' : 'a'); }
bool drv_get_agc(void) { return g_agc; }
/* 電流設定の記録（FR-DRV-06 の検査用） */
static uint16_t g_cur_last;
static unsigned g_cur_calls;
static unsigned g_reset_calls;      /* drv_pulse_reset の呼び出し回数（FR-DRV-08） */
void drv_set_current_ma(uint16_t ma, uint32_t v) { (void)v; g_cur_last = ma; g_cur_calls++; }
void drv_set_current_min(void) {}
void drv_pulse_reset(void) { g_reset_calls++; }
drv_fault_t drv_read_fault(void) { return g_lo_fault; }
void drv_fault_irq_arm(bool a) { (void)a; g_arm_calls++; }

static uint32_t g_vm_mv = 24000;
static int16_t g_board_temp = 250;   /* 基板温度 [0.1 °C]（既定 25.0 °C） */
void monitor_init(void) {}
void monitor_sample(monitor_values_t *out, bool ad)
{
    (void)ad;
    out->vdda_mv = 3300u;
    out->vm_mv = g_vm_mv;
    out->board_temp_dc = g_board_temp;
    out->mcu_temp_dc = 300;
    out->ad_in_mv = 0xFFFFu;
}

void position_init(void) {}
void position_poll_10ms(uint32_t n) { (void)n; }
static bool g_pos_valid;   /* position_valid の戻り値（自動 SYNC のテスト用） */
bool position_valid(void) { return g_pos_valid; }
/* position スタブの値（既定は無効時の値）。SYNC_POSITION の経路検査用に引数を記録する */
static uint16_t g_raw = 0xFFFFu;
static int16_t g_shaft = (int16_t)0x8000;
static uint8_t g_pstatus;
static uint16_t g_axis_off;                         /* position_axis_count に渡された SENSOR_OFFSET */
static bool g_sync_ok = true;                       /* position_sync_steps の戻り値（false = N が INT32_MAX 超） */
static bool g_sync_calc;                            /* true なら要求仕様 FR-POS-06 の式で結果を計算する（false は 0） */
static int16_t g_sync_a;
static uint16_t g_sync_gear, g_sync_spr;
static uint8_t g_sync_ms;
uint16_t position_raw(void) { return g_raw; }
uint8_t position_status_bits(void) { return g_pstatus; }
void position_pa7_set(uint8_t m, bool d) { (void)m; (void)d; }
int16_t position_axis_count(uint16_t r, uint16_t o) { g_axis_off = o; return (int16_t)r; }
int16_t position_shaft_angle(uint16_t r, uint16_t o) { (void)r; (void)o; return g_shaft; }
bool position_sync_steps(int16_t a, uint16_t g, uint16_t s, uint8_t m, int32_t *o)
{
    g_sync_a = a; g_sync_gear = g; g_sync_spr = s; g_sync_ms = m;
    if (!g_sync_ok) {
        return false;
    }
    *o = 0;
    if (g_sync_calc) {
        /* FR-POS-06: a × N / 4096 を四捨五入（N = GEAR_RATIO × STEPS_PER_REV × MICROSTEP） */
        int64_t n = (int64_t)g * s * m;
        *o = (int32_t)(((int64_t)a * n + 2048) >> 12);   /* 符号付き。半分は +∞ 方向へ切り上げ */
    }
    return true;
}

void ui_update(uint32_t n, const ui_view_t *v) { (void)n; (void)v; }
void ui_scan_switches(void) {}
static bool g_sw1, g_sw2;   /* SWITCH1・SWITCH2（ジョグ） */
bool ui_sw1(void) { return g_sw1; }
bool ui_sw2(void) { return g_sw2; }

void comm_init(uint8_t id) { (void)id; }
void comm_poll(void) {}
static unsigned g_notify_calls;                     /* comm_notify_fault の呼び出し回数と最後の引数（FR-COM-10） */
static uint8_t g_notify_state, g_notify_fault;
static uint32_t g_last_req;                         /* comm_last_request_ms の戻り値 */
void comm_notify_fault(uint8_t s, uint8_t f) { g_notify_calls++; g_notify_state = s; g_notify_fault = f; }
uint32_t comm_last_request_ms(void) { return g_last_req; }
uint32_t comm_activity_count(void) { return 0; }
bool comm_bus_degraded(void) { return false; }

uint8_t board_read_address_id(void) { return 5; }
bool board_pwr_external(void) { return false; }

/* ---------------------------------------------------------------- 偽物：Flash（既定は保存設定なし） */

FLASH_TypeDef g_flash_regs;

#define NV_PAGE_BYTES 2048u
static uint8_t g_nv[2u * NV_PAGE_BYTES];   /* 設定領域（2 ページ）。nv_clear で消去状態（保存設定なし）にする */

void test_nv_memcpy(void *dst, uint32_t addr, uint32_t n)
{
    uint32_t off = addr - NV_BASE;
    if (off + n <= sizeof g_nv) {
        memcpy(dst, &g_nv[off], n);
    } else {
        memset(dst, 0xFF, n);
    }
}

static void nv_clear(void)
{
    memset(g_nv, 0xFF, sizeof g_nv);
}

static uint32_t crc32_ref(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

/* 保存設定（版 3、連番 1。VM 低電圧しきい値は旧版なので既定値になる）を 1 件置く。レコードは settings.c と同じ 64 バイト（"NESM"、版、大きさ、連番、設定、CRC） */
static void nv_put(const settings_t *s)
{
    uint8_t rec[64];
    memset(rec, 0xFF, sizeof rec);
    uint32_t magic = 0x4D53454Eu;
    uint16_t ver = 3, size = 40;
    uint32_t seq = 1;
    memcpy(rec + 0, &magic, 4);
    memcpy(rec + 4, &ver, 2);
    memcpy(rec + 6, &size, 2);
    memcpy(rec + 8, &seq, 4);
    memcpy(rec + 16, s, 40);
    uint32_t crc = crc32_ref(rec, 60);
    memcpy(rec + 60, &crc, 4);
    memcpy(g_nv, rec, sizeof rec);
}

/* 保存設定（版 4、連番 1）を 1 件置く。版 4 は設定が 48 バイトで 12 バイト目から */
static void nv_put_v4(const settings_t *s)
{
    uint8_t rec[64];
    memset(rec, 0xFF, sizeof rec);
    uint32_t magic = 0x4D53454Eu;
    uint16_t ver = 4, size = 48;
    uint32_t seq = 1;
    memcpy(rec + 0, &magic, 4);
    memcpy(rec + 4, &ver, 2);
    memcpy(rec + 6, &size, 2);
    memcpy(rec + 8, &seq, 4);
    memcpy(rec + 12, s, 48);
    uint32_t crc = crc32_ref(rec, 60);
    memcpy(rec + 60, &crc, 4);
    memcpy(g_nv, rec, sizeof rec);
}

HAL_StatusTypeDef HAL_FLASH_Unlock(void) { return HAL_OK; }
HAL_StatusTypeDef HAL_FLASH_Lock(void) { return HAL_OK; }
HAL_StatusTypeDef HAL_FLASH_Program(uint32_t t, uint32_t a, uint64_t d)
{
    (void)t; (void)a; (void)d;
    return HAL_ERROR;
}
HAL_StatusTypeDef HAL_FLASHEx_Erase(FLASH_EraseInitTypeDef *i, uint32_t *e)
{
    (void)i; (void)e;
    return HAL_ERROR;
}

/* ---------------------------------------------------------------- テストの道具 */

static uint32_t g_now = 1000;

static void tick10(unsigned n)
{
    while (n--) {
        g_now += 10u;
        app_tick_10ms(g_now);
    }
}

/* 起動して、停止中の DISABLED にする（保存設定は nv_clear / nv_put で用意しておく） */
static void boot(void)
{
    g_calls_n = 0;
    g_calls[0] = 0;
    g_running = g_pending = false;
    g_sim = g_touched = g_pos_valid = false;
    g_dir = g_pend_dir = 0;
    g_sw1 = g_sw2 = false;
    g_gpioa.IDR = 0xFFFFFFFFu;  /* J10 入力はすべて High（アクティブ Low の既定では非作動） */
    g_setpos_ok = true;
    g_vary = false;
    g_pos = 0;
    g_vm_mv = 24000;
    g_board_temp = 250;
    g_raw = 0xFFFFu;
    g_shaft = (int16_t)0x8000;
    g_pstatus = 0;
    g_sync_ok = true;
    g_sync_calc = false;
    g_last_req = 0;
    g_notify_calls = 0;
    g_reset_calls = 0;
    g_awake = false;
    g_agc = false;              /* リセット直後は Low（FR-SYS-02） */
    g_agc_calls = g_arm_calls = 0;
    g_lo_fault = DRV_FAULT_NONE;
    dlog_clear();
    app_init();                 /* 保存設定を読み込む。なければ工場出荷値。state = NO_VM */
    tick10(6);                  /* VM が安定するまで 50 ms。NO_VM → DISABLED */
}

/* 設定を工場出荷値にし、停止中の DISABLED にする */
static void setup(void)
{
    nv_clear();
    boot();
}

static void tick1(unsigned n)
{
    while (n--) {
        g_now += 1u;
        app_tick_1ms(g_now);
    }
}

static uint8_t rd8(uint8_t reg)
{
    uint8_t b;
    app_reg_read(reg, 1, &b);
    return b;
}

static uint16_t rd16(uint8_t reg)
{
    uint8_t b[2];
    app_reg_read(reg, 2, b);
    return (uint16_t)(b[0] | (b[1] << 8));
}

static uint32_t rd32(uint8_t reg)
{
    uint8_t b[4];
    app_reg_read(reg, 4, b);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint8_t wr(uint8_t reg, const uint8_t *d, uint8_t len)
{
    return app_reg_write(reg, d, len);
}

static uint8_t wr8(uint8_t reg, uint8_t v)
{
    return app_reg_write(reg, &v, 1);
}

static uint8_t wr16(uint8_t reg, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    return app_reg_write(reg, b, 2);
}

static uint8_t wr32(uint8_t reg, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    return app_reg_write(reg, b, 4);
}

#define R_STATE      0x04
#define R_CMD_RESULT 0x07
#define R_CFG_STATUS 0x18
#define R_FAULT      0x05

static void to_enabled(void)
{
    setup();
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    CHECK(rd8(R_STATE) == APP_ENABLED);
}

/* ---------------------------------------------------------------- 読み出し：固定値・既定値・マップ外 */

static void test_read_fixed_and_defaults(void)
{
    setup();
    CHECK(rd8(0x00) == DEVICE_ID);
    CHECK(rd8(0x00) == 0xA3);                 /* DEVICE_ID: 0xA3 固定 */
    CHECK(rd8(0x01) == FW_VERSION_MAJOR);
    CHECK(rd8(0x02) == FW_VERSION_MINOR);
    CHECK(rd8(0x03) == 5);                    /* BOARD_ID: DIP 値 */
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK(rd8(0x05) == 0);                    /* FAULT */
    CHECK(rd8(0x06) == 0);                    /* STATUS */
    CHECK(rd8(R_CMD_RESULT) == 0);

    /* 工場出荷値（レジスタ表） */
    CHECK(rd16(0x20) == 1000);
    CHECK(rd16(0x22) == 500);
    CHECK(rd8(0x24) == 16);
    CHECK(rd8(0x25) == 0x02);
    CHECK(rd16(0x26) == 0);
    CHECK(rd32(0x28) == 3200);
    CHECK(rd32(0x2C) == 16000);
    CHECK(rd32(0x30) == 16000);
    CHECK(rd32(0x34) == 200);
    CHECK(rd32(0x38) == 1600);
    CHECK(rd16(0x3C) == 500);
    CHECK(rd16(0x3E) == 200);
    CHECK(rd16(0x54) == 20);
    CHECK(rd16(0x56) == 0);
    CHECK(rd8(0x58) == 1);
    CHECK(rd8(0x1E) == 0);                    /* INPUT_STATUS（J10 未使用） */
    CHECK(rd8(0x59) == 0);                    /* J10_MODE: 0（未使用） */
    CHECK(rd16(0x5A) == 800);                 /* HOME_SPEED */
    CHECK(rd32(0x5C) == 0);                   /* ENC_COUNT */
    CHECK(rd16(0x60) == 6000);                /* VM_UV_FAST_MV */
    CHECK(rd16(0x62) == 8500);                /* VM_UV_SLOW_MV */
    CHECK(rd16(0x64) == 1000);                /* VM_UV_SLOW_MS */
    CHECK(rd16(0x66) == 100);                 /* VM_UV_FAST_MS */
}

static void test_read_little_endian_and_span(void)
{
    setup();
    CHECK(wr32(0x28, 0x00012345u) == RESULT_OK);   /* 74565 step/s */
    uint8_t b[6];
    app_reg_read(0x28, 4, b);
    CHECK(b[0] == 0x45 && b[1] == 0x23 && b[2] == 0x01 && b[3] == 0x00);   /* リトルエンディアン */
    CHECK(wr16(0x22, 0x0123) == RESULT_OK);
    app_reg_read(0x22, 2, b);
    CHECK(b[0] == 0x23 && b[1] == 0x01);

    /* 複数レジスタにまたがる読み出し：0x20 から 6 バイト = RUN(2) HOLD(2) MICROSTEP FLAGS */
    app_reg_read(0x20, 6, b);
    CHECK(b[0] == (1000 & 0xFF) && b[1] == (1000 >> 8));
    CHECK(b[2] == 0x23 && b[3] == 0x01);
    CHECK(b[4] == 16 && b[5] == 0x02);
    /* レジスタの途中から読む */
    app_reg_read(0x29, 3, b);
    CHECK(b[0] == 0x23 && b[1] == 0x01 && b[2] == 0x00);
    /* 長さ 1〜6 */
    for (uint8_t len = 1; len <= 6; len++) {
        uint8_t o[6] = {0};
        app_reg_read(0x00, len, o);
        CHECK(o[0] == 0xA3);
    }
}

static void test_read_out_of_map_and_zero_regs(void)
{
    setup();
    uint8_t b[6];
    /* マップ外（0x68 以降）は 0xFF。0xFF をまたぐ読み出しも */
    app_reg_read(0x68, 6, b);
    for (int i = 0; i < 6; i++) CHECK(b[i] == 0xFF);
    app_reg_read(0xFA, 6, b);
    for (int i = 0; i < 6; i++) CHECK(b[i] == 0xFF);
    app_reg_read(0x80, 1, b);
    CHECK(b[0] == 0xFF);
    /* マップの内側から外側へまたがる読み出し：外側のバイトは 0xFF（0x66〜0x67 は仕様ではマップ内） */
    app_reg_read(0x66, 6, b);
    CHECK(b[0] == 100 && b[1] == 0);
    for (int i = 2; i < 6; i++) CHECK(b[i] == 0xFF);

    /* 0x40〜0x50 は書き込み専用で、読み出すと 0。値を書いた後も 0 */
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    CHECK(wr32(0x4C, 12345u) == RESULT_OK);
    CHECK(wr32(0x44, 777u) == RESULT_OK);
    app_reg_read(0x40, 6, b);
    for (int i = 0; i < 6; i++) CHECK(b[i] == 0);
    app_reg_read(0x46, 6, b);
    for (int i = 0; i < 6; i++) CHECK(b[i] == 0);
    CHECK(rd32(0x4C) == 0);
    CHECK(rd8(0x50) == 0);
    /* 0x1E（INPUT_STATUS、J10 未使用で 0）、0x1F は予約（0） */
    CHECK(rd8(0x1E) == 0);
    CHECK(rd8(0x1F) == 0);
}

/* ---------------------------------------------------------------- 書き込み：範囲 */

typedef struct {
    uint8_t reg;
    uint8_t size;
    uint32_t lo, hi;        /* 受け付ける範囲 */
    uint32_t bad_lo, bad_hi;/* 範囲外の値（bad_lo == bad_hi の 2 点を見る。0xFFFFFFFF なら無効） */
} range_t;

static uint32_t rd_n(uint8_t reg, uint8_t size)
{
    return size == 1 ? rd8(reg) : (size == 2 ? rd16(reg) : rd32(reg));
}

static uint8_t wr_n(uint8_t reg, uint8_t size, uint32_t v)
{
    return size == 1 ? wr8(reg, (uint8_t)v) : (size == 2 ? wr16(reg, (uint16_t)v) : wr32(reg, v));
}

static void test_write_ranges(void)
{
    /* レジスタ表の範囲（3.8 節）。範囲外の値は反映せず CMD_RESULT=2 */
    static const range_t t[] = {
        {0x20, 2, 250, 3000, 249, 3001},
        {0x22, 2, 250, 3000, 249, 3001},
        {0x28, 4, 1, 100000, 0, 100001},
        {0x2C, 4, 1, 10000000, 0, 10000001},
        {0x30, 4, 1, 10000000, 0, 10000001},
        {0x34, 4, 1, 100000, 0, 100001},
        {0x38, 4, 1, 100000, 0, 100001},
        {0x54, 2, 1, 1000, 0, 1001},
        {0x56, 2, 0, 4095, 4096, 65535},
        {0x58, 1, 0, 2, 3, 255},
        {0x59, 1, 0, 2, 3, 255},
        {0x5A, 2, 1, 65535, 0, 0},
        /* VM 低電圧しきい値。fast < slow が必要なので、fast の上端は slow（既定 8500）未満、slow の下端は fast（既定 6000）超 */
        {0x60, 2, 1000, 8499, 999, 8500},
        {0x62, 2, 6001, 27000, 6000, 27001},
        {0x64, 2, 10, 60000, 9, 60001},
        {0x66, 2, 10, 60000, 9, 60001},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        const range_t *r = &t[i];
        setup();
        /* 範囲の端は受け付ける */
        CHECK(wr_n(r->reg, r->size, r->lo) == RESULT_OK);
        CHECK(rd_n(r->reg, r->size) == r->lo);
        CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
        CHECK(wr_n(r->reg, r->size, r->hi) == RESULT_OK);
        CHECK(rd_n(r->reg, r->size) == r->hi);
        /* 範囲外は反映せず 2 */
        uint32_t keep = rd_n(r->reg, r->size);
        CHECK(wr_n(r->reg, r->size, r->bad_lo) == RESULT_INVALID);
        CHECK(rd_n(r->reg, r->size) == keep);
        CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
        CHECK(wr_n(r->reg, r->size, r->bad_hi) == RESULT_INVALID);
        CHECK(rd_n(r->reg, r->size) == keep);
        /* 次の正しい書き込みで CMD_RESULT は 0 に戻る */
        CHECK(wr_n(r->reg, r->size, r->lo) == RESULT_OK);
        CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
    }
}

/* 試験 15：RUN_CURRENT 3500 → 反映せず CMD_RESULT=2 */
static void test_run_current_3500(void)
{
    setup();
    CHECK(wr16(0x20, 3500) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == 2);
    CHECK(rd16(0x20) == 1000);
}

static void test_write_microstep_and_flags(void)
{
    setup();
    static const uint8_t ok[] = {1, 2, 4, 8, 16, 32};
    for (unsigned i = 0; i < sizeof ok; i++) {
        CHECK(wr8(0x24, ok[i]) == RESULT_OK);
        CHECK(rd8(0x24) == ok[i]);
    }
    static const uint8_t ng[] = {0, 3, 5, 6, 7, 12, 64, 128, 255};
    CHECK(wr8(0x24, 8) == RESULT_OK);
    for (unsigned i = 0; i < sizeof ng; i++) {
        CHECK(wr8(0x24, ng[i]) == RESULT_INVALID);
        CHECK(rd8(0x24) == 8);
    }
    /* FLAGS：bit0 方向反転、bit1 ローカルジョグ、bit2 センサ方向 */
    for (uint8_t f = 0; f <= 7u; f++) {
        CHECK(wr8(0x25, f) == RESULT_OK);
        CHECK(rd8(0x25) == f);
    }
    /* 未定義のビット（bit5〜7）を含む値は反映しない */
    CHECK(wr8(0x25, 0x03) == RESULT_OK);
    CHECK(wr8(0x25, 0x83) == RESULT_INVALID);
    CHECK(wr8(0x25, 0x23) == RESULT_INVALID);
    CHECK(rd8(0x25) == 0x03);
    /* 16bit の全範囲が有効なレジスタ */
    CHECK(wr16(0x26, 0) == RESULT_OK);
    CHECK(wr16(0x26, 65535) == RESULT_OK);
    CHECK(rd16(0x26) == 65535);
    CHECK(wr16(0x3C, 0) == RESULT_OK);
    CHECK(wr16(0x3C, 65535) == RESULT_OK);
    CHECK(rd16(0x3C) == 65535);
    CHECK(wr16(0x3E, 1) == RESULT_OK);
    CHECK(wr16(0x3E, 65535) == RESULT_OK);
    CHECK(rd16(0x3E) == 65535);
}

/* 分割の変更は停止中のみ（レジスタ表 0x24） */
static void test_microstep_only_when_stopped(void)
{
    to_enabled();
    g_running = true;
    CHECK(wr8(0x24, 8) == RESULT_REJECTED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
    CHECK(rd8(0x24) == 16);
    g_running = false;
    g_pending = true;
    CHECK(wr8(0x24, 8) == RESULT_REJECTED);
    CHECK(rd8(0x24) == 16);
    g_pending = false;
    CHECK(wr8(0x24, 8) == RESULT_OK);
    CHECK(rd8(0x24) == 8);
    /* 移動中でも他の設定は変えられる */
    g_running = true;
    CHECK(wr16(0x20, 1500) == RESULT_OK);
    g_running = false;
}

/* ---------------------------------------------------------------- 書き込み：32bit の全バイト条件、複数レジスタ（FR-COM-08） */

static void test_partial_32bit_writes(void)
{
    static const uint8_t regs[] = {0x28, 0x2C, 0x30, 0x34, 0x38};
    const uint8_t d[6] = {0x11, 0x22, 0x00, 0x00, 0x55, 0x66};   /* 4 バイトで 0x2211 = 8721（全レジスタの範囲内） */
    for (unsigned i = 0; i < sizeof regs; i++) {
        setup();
        uint32_t before = rd32(regs[i]);
        /* 1〜3 バイトだけの書き込みは反映せず 2 */
        for (uint8_t len = 1; len <= 3u; len++) {
            CHECK(wr(regs[i], d, len) == RESULT_INVALID);
            CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
            CHECK(rd32(regs[i]) == before);
        }
        /* 下位側に外れる（レジスタの途中から始まる）書き込みも反映しない */
        CHECK(wr((uint8_t)(regs[i] + 1u), d, 3) == RESULT_INVALID);
        CHECK(wr((uint8_t)(regs[i] + 2u), d, 2) == RESULT_INVALID);
        CHECK(rd32(regs[i]) == before);
        /* 4 バイト全てなら反映 */
        CHECK(wr(regs[i], d, 4) == RESULT_OK);
        CHECK(rd32(regs[i]) == 0x2211u);
    }
}

static void test_partial_move_commands(void)
{
    static const uint8_t regs[] = {0x40, 0x44, 0x48, 0x4C};
    const uint8_t d[4] = {0x01, 0x00, 0x00, 0x00};
    for (unsigned i = 0; i < sizeof regs; i++) {
        to_enabled();
        g_calls_n = 0;
        g_calls[0] = 0;
        for (uint8_t len = 1; len <= 3u; len++) {
            CHECK(wr(regs[i], d, len) == RESULT_INVALID);
        }
        CHECK(g_calls_n == 0u);   /* 部分書き込みでは動作指令を実行しない */
        CHECK(wr(regs[i], d, 4) == RESULT_OK);
        CHECK(g_calls_n == 1u);
    }
    /* 移動指令の値は符号付き 32bit（リトルエンディアン） */
    to_enabled();
    CHECK(wr32(0x40, 0xFFFFFFFEu) == RESULT_OK);
    CHECK(g_to == -2);
    CHECK(wr32(0x44, 0x80000000u) == RESULT_OK);
    CHECK(g_by == INT32_MIN);
    CHECK(wr32(0x48, 0x7FFFFFFFu) == RESULT_OK);
    CHECK(g_run == INT32_MAX);
    CHECK(wr32(0x4C, 0xFFFFFF00u) == RESULT_OK);
    CHECK(g_setpos_arg == -256);
}

/* 16bit レジスタ：仕様 FR-COM-08 は 32bit だけを規定している。実装は 16bit も全バイトでなければ反映しない */
static void test_partial_16bit_writes(void)
{
    static const uint8_t regs[] = {0x20, 0x22, 0x26, 0x3C, 0x3E, 0x54, 0x56, 0x5A, 0x60, 0x62, 0x64, 0x66};
    for (unsigned i = 0; i < sizeof regs; i++) {
        setup();
        uint16_t before = rd16(regs[i]);
        CHECK(wr8(regs[i], 0x77) == RESULT_INVALID);
        CHECK(rd16(regs[i]) == before);
        CHECK(wr8((uint8_t)(regs[i] + 1u), 0x01) == RESULT_INVALID);
        CHECK(rd16(regs[i]) == before);
    }
}

static void test_multi_register_write(void)
{
    setup();
    /* 0x24 MICROSTEP と 0x25 FLAGS を 1 フレームで */
    const uint8_t d1[] = {4, 0x05};
    CHECK(wr(0x24, d1, 2) == RESULT_OK);
    CHECK(rd8(0x24) == 4);
    CHECK(rd8(0x25) == 0x05);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);

    /* 0x20 から 6 バイト：RUN、HOLD、MICROSTEP、FLAGS */
    const uint8_t d2[] = {0xDC, 0x05, 0x58, 0x02, 0x08, 0x03};   /* 1500, 600, 8, 3 */
    CHECK(wr(0x20, d2, 6) == RESULT_OK);
    CHECK(rd16(0x20) == 1500);
    CHECK(rd16(0x22) == 600);
    CHECK(rd8(0x24) == 8);
    CHECK(rd8(0x25) == 0x03);

    /* 一部が範囲外：範囲外のレジスタだけ反映せず、結果は 2。ほかは反映する */
    const uint8_t d3[] = {0xAC, 0x0D, 0x58, 0x02};   /* RUN 3500（範囲外）、HOLD 600 */
    CHECK(wr(0x20, d3, 4) == RESULT_INVALID);
    CHECK(rd16(0x20) == 1500);
    CHECK(rd16(0x22) == 600);
    const uint8_t d4[] = {0xB8, 0x0B, 0x00, 0x00};   /* RUN 3000、HOLD 0（範囲外） */
    CHECK(wr(0x20, d4, 4) == RESULT_INVALID);
    CHECK(rd16(0x20) == 3000);
    CHECK(rd16(0x22) == 600);

    /* 32bit レジスタ全体 + 次のレジスタの一部（0x28 は 4 バイトそろい、0x2C は 2 バイトだけ）：結果 2、0x28 だけ反映 */
    const uint8_t d5[] = {0x10, 0x27, 0x00, 0x00, 0x01, 0x00};   /* MAX_SPEED 10000 */
    uint32_t accel = rd32(0x2C);
    CHECK(wr(0x28, d5, 6) == RESULT_INVALID);
    CHECK(rd32(0x28) == 10000);
    CHECK(rd32(0x2C) == accel);

    /* 2 つの 32bit レジスタにまたがる中途半端な書き込み：どちらも反映しない */
    uint32_t mx = rd32(0x28);
    CHECK(wr(0x2A, d5, 4) == RESULT_INVALID);
    CHECK(rd32(0x28) == mx);
    CHECK(rd32(0x2C) == accel);

    /* アドレス昇順で反映する：0x4C（SET_POSITION）の後に 0x50（COMMAND）が実行される */
    to_enabled();
    g_calls_n = 0;
    g_calls[0] = 0;
    const uint8_t d6[] = {0x0A, 0x00, 0x00, 0x00, CMD_STOP};
    CHECK(wr(0x4C, d6, 5) == RESULT_OK);
    CHECK(strcmp(g_calls, "PS") == 0);
    CHECK(g_setpos_arg == 10);
}

/* ---------------------------------------------------------------- 書き込み：読み出し専用・マップ外 */

static void test_write_read_only_and_unmapped(void)
{
    setup();
    static const uint8_t ro[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x0B, 0x0C, 0x10,
                                 0x12, 0x14, 0x16, 0x18, 0x19, 0x1A, 0x1C, 0x1E, 0x1F, 0x68, 0x69, 0x7F, 0xFF};
    for (unsigned i = 0; i < sizeof ro; i++) {
        uint8_t before = rd8(ro[i]);
        CHECK(wr8(ro[i], 0x5A) == RESULT_INVALID);
        CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
        if (ro[i] != R_CMD_RESULT) {
            CHECK(rd8(ro[i]) == before);   /* CMD_RESULT 以外は変わらない */
        }
    }
    /* 書き込み可能なレジスタの値を読み出し専用レジスタとまとめて書く：書き込み可能な側だけ反映し、結果は 2 */
    const uint8_t m[] = {0x10, 0x00};                      /* 0x1E,0x1F: 読み出し専用 */
    CHECK(wr(0x1E, m, 2) == RESULT_INVALID);
    const uint8_t mix[] = {0x00, 0x00, 0xE8, 0x03};        /* 0x1E,0x1F（読み出し専用）+ 0x20 RUN_CURRENT = 1000 */
    CHECK(wr16(0x20, 2000) == RESULT_OK);
    CHECK(wr(0x1E, mix, 4) == RESULT_INVALID);
    CHECK(rd16(0x20) == 1000);   /* 同じフレームの書き込み可能な側は反映する */
}

/* ---------------------------------------------------------------- 動作指令・COMMAND の結果 */

static void test_motion_commands_require_enabled(void)
{
    setup();   /* DISABLED */
    CHECK(wr32(0x40, 100) == RESULT_REJECTED);
    CHECK(wr32(0x44, 100) == RESULT_REJECTED);
    CHECK(wr32(0x48, 100) == RESULT_REJECTED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
    CHECK(g_calls_n == 0u);

    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(wr32(0x40, 100) == RESULT_OK);
    CHECK(g_to == 100);
    CHECK(wr32(0x44, (uint32_t)-50) == RESULT_OK);
    CHECK(g_by == -50);
    CHECK(wr32(0x48, 800) == RESULT_OK);
    CHECK(g_run == 800);

    /* SET_POSITION は停止中のみ */
    g_setpos_ok = false;
    CHECK(wr32(0x4C, 5) == RESULT_REJECTED);
    g_setpos_ok = true;
    CHECK(wr32(0x4C, 5) == RESULT_OK);
}

static void test_command_register(void)
{
    setup();
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK(wr8(0x50, CMD_DISABLE) == RESULT_REJECTED);   /* DISABLED では DISABLE は拒否 */
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_REJECTED);
    g_calls_n = 0;
    g_calls[0] = 0;
    CHECK(wr8(0x50, CMD_STOP) == RESULT_OK);
    CHECK(strcmp(g_calls, "S") == 0);
    CHECK(wr8(0x50, CMD_ESTOP) == RESULT_OK);
    CHECK(strcmp(g_calls, "SE") == 0);
    CHECK(wr8(0x50, CMD_DISABLE) == RESULT_OK);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK(wr8(0x50, CMD_CLEAR_FAULT) == RESULT_REJECTED);   /* FAULT 以外では拒否 */
    /* 未定義のコマンド */
    CHECK(wr8(0x50, 0) == RESULT_INVALID);
    CHECK(wr8(0x50, 99) == RESULT_INVALID);
    CHECK(wr8(0x50, 255) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    /* 保存設定がないとき LOAD は 3（保存設定なし） */
    CHECK(wr8(0x50, CMD_LOAD_SETTINGS) == RESULT_FAILED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_FAILED);
    /* 動作中は設定の保存・読み込み・工場出荷値を拒否 */
    g_running = true;
    CHECK(wr8(0x50, CMD_SAVE_SETTINGS) == RESULT_REJECTED);
    CHECK(wr8(0x50, CMD_LOAD_SETTINGS) == RESULT_REJECTED);
    CHECK(wr8(0x50, CMD_FACTORY_SETTINGS) == RESULT_REJECTED);
    g_running = false;
    /* FACTORY_SETTINGS：工場出荷値に戻り、未保存の変更ありになる（CONFIG_STATUS bit1） */
    CHECK(wr16(0x20, 2000) == RESULT_OK);
    CHECK((rd8(R_CFG_STATUS) & 0x02) != 0);
    CHECK(wr8(0x50, CMD_FACTORY_SETTINGS) == RESULT_OK);
    CHECK(rd16(0x20) == 1000);
}

/* ブロードキャスト指令：CMD_RESULT は更新しない */
static void test_broadcast_command(void)
{
    setup();
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    CHECK(wr32(0x40, 1) == RESULT_OK);
    CHECK(wr16(0x20, 3500) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    g_calls_n = 0;
    g_calls[0] = 0;
    app_broadcast_command(CMD_STOP);
    CHECK(strcmp(g_calls, "S") == 0);
    app_broadcast_command(CMD_ESTOP);
    CHECK(strcmp(g_calls, "SE") == 0);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);   /* 変わらない */
    app_broadcast_command(CMD_DISABLE);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
}

/* ---------------------------------------------------------------- 読み出しのスナップショット（FR-COM-06） */

/* 値が読み出しのたびに変わる状況で、1 フレーム内の多バイト値が別々の時点の値の混ざりにならない。
 * POSITION（0x08）と SPEED（0x0C）は app_reg_read の呼び出し 1 回につき 1 回ずつだけ取得される */
static void test_read_snapshot(void)
{
    setup();
    g_vary = true;
    g_pos_calls = g_speed_calls = 0;

    uint32_t last_pos = 0;
    for (unsigned i = 0; i < 20u; i++) {
        uint8_t b[6];
        unsigned p0 = g_pos_calls, s0 = g_speed_calls;
        app_reg_read(0x08, 6, b);   /* POSITION(4) + SPEED の下位 2 バイト */
        /* 1 回の読み出しで POSITION、SPEED を取得するのは 1 回ずつ */
        CHECK(g_pos_calls == p0 + 1u);
        CHECK(g_speed_calls == s0 + 1u);
        uint32_t pos = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
        uint32_t expect_pos = 0x01020304u + p0 * 0x04040404u;
        CHECK(pos == expect_pos);
        uint32_t expect_speed = 0x11223344u + s0 * 0x01010101u;
        CHECK(b[4] == (uint8_t)expect_speed && b[5] == (uint8_t)(expect_speed >> 8));
        if (i > 0) {
            CHECK(pos != last_pos);   /* 値は実際に変化している（偽物が働いている） */
        }
        last_pos = pos;
    }
    /* SPEED の上位バイトと、そのあとのレジスタをまたぐ読み出し */
    uint8_t b[6];
    unsigned s0 = g_speed_calls;
    app_reg_read(0x0A, 6, b);   /* POSITION の上位 2 バイト + SPEED(4) */
    uint32_t sp = (uint32_t)b[2] | ((uint32_t)b[3] << 8) | ((uint32_t)b[4] << 16) | ((uint32_t)b[5] << 24);
    CHECK(sp == 0x11223344u + s0 * 0x01010101u);
    g_vary = false;
}

/* ---------------------------------------------------------------- 設定の変更が反映される（CONFIG_STATUS） */

static void test_config_status_dirty(void)
{
    setup();
    uint8_t before = rd8(R_CFG_STATUS);
    /* 値が変わらない書き込みでは未保存の変更ありにならない（初期状態が 0 のとき） */
    if ((before & 0x02) == 0) {
        CHECK(wr16(0x20, 1000) == RESULT_OK);
        CHECK((rd8(R_CFG_STATUS) & 0x02) == 0);
    }
    CHECK(wr16(0x20, 1100) == RESULT_OK);
    CHECK((rd8(R_CFG_STATUS) & 0x02) != 0);
    /* 保存設定なしで起動したので bit0（読み込み済み）は 0 */
    CHECK((rd8(R_CFG_STATUS) & 0x01) == 0);
}

/* ---------------------------------------------------------------- P2：J10 のレジスタ（0x1E、0x59〜0x5F）。マップ末尾付近は 0x60〜0x67 の VM しきい値も見る */

static void test_j10_registers(void)
{
    setup();
    /* ENC_COUNT は 0x5C〜0x5F。0x5F は最上位バイト（0）で、続く 0x60 は VM_UV_FAST_MV の下位。マップの末尾は 0x67 */
    uint8_t b[6];
    app_reg_read(0x5F, 2, b);
    CHECK(b[0] == 0 && b[1] == (6000 & 0xFF));
    app_reg_read(0x67, 2, b);
    CHECK(b[0] == 0 && b[1] == 0xFF);   /* VM_UV_FAST_MS（100）の上位バイトとマップ外 */
    app_reg_read(0x58, 6, b);   /* PA7_MODE、J10_MODE、HOME_SPEED(2)、ENC_COUNT の下位 2 バイト */
    CHECK(b[0] == 1 && b[1] == 0 && b[2] == (800 & 0xFF) && b[3] == (800 >> 8) && b[4] == 0 && b[5] == 0);

    /* J10_MODE：0〜2、書いた値が読める。未保存の変更ありになる */
    CHECK(wr8(0x59, 1) == RESULT_OK);
    CHECK(rd8(0x59) == 1);
    CHECK((rd8(R_CFG_STATUS) & 0x02) != 0);
    CHECK(wr8(0x59, 2) == RESULT_OK);
    CHECK(rd8(0x59) == 2);
    CHECK(wr8(0x59, 3) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    CHECK(rd8(0x59) == 2);

    /* HOME_SPEED：1〜65535、0 は反映せず 2。1 バイトだけの書き込み（部分書き込み）は拒否 */
    CHECK(wr16(0x5A, 0x1234) == RESULT_OK);
    CHECK(rd16(0x5A) == 0x1234);
    CHECK(wr16(0x5A, 0) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    CHECK(rd16(0x5A) == 0x1234);
    CHECK(wr8(0x5A, 0x77) == RESULT_INVALID);
    CHECK(wr8(0x5B, 0x77) == RESULT_INVALID);
    CHECK(rd16(0x5A) == 0x1234);
    /* 0x58 から 4 バイトの 1 フレーム（PA7_MODE、J10_MODE、HOME_SPEED） */
    const uint8_t d[] = {0, 1, 0x20, 0x03};
    CHECK(wr(0x58, d, 4) == RESULT_OK);
    CHECK(rd8(0x58) == 0 && rd8(0x59) == 1 && rd16(0x5A) == 800);

    /* INPUT_STATUS（0x1E）と ENC_COUNT（0x5C〜0x5F）は読み出し専用：書くと 2、値は 0 のまま */
    for (uint8_t a = 0x5C; a <= 0x5F; a++) {
        CHECK(wr8(a, 0x5A) == RESULT_INVALID);
        CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    }
    CHECK(wr32(0x5C, 5) == RESULT_INVALID);
    CHECK(rd32(0x5C) == 0);
    CHECK(wr8(0x1E, 0xFF) == RESULT_INVALID);
    CHECK(rd8(0x1E) == 0);
    /* 0x68 以降は書けない */
    CHECK(wr8(0x68, 1) == RESULT_INVALID);
    CHECK(wr(0x66, d, 4) == RESULT_INVALID);   /* マップの内側から外側へまたがる書き込み */
}

/* J10_MODE は停止中（パルス出力なし）のみ書ける。動作中は 1（FR-J10-02）。HOME_SPEED は制限しない */
static void test_j10_mode_only_when_stopped(void)
{
    to_enabled();
    g_running = true;
    CHECK(wr8(0x59, 1) == RESULT_REJECTED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
    CHECK(rd8(0x59) == 0);
    CHECK(wr16(0x5A, 1000) == RESULT_OK);
    g_running = false;
    g_pending = true;
    CHECK(wr8(0x59, 2) == RESULT_REJECTED);
    CHECK(rd8(0x59) == 0);
    g_pending = false;
    CHECK(wr8(0x59, 2) == RESULT_OK);   /* ENABLED でも停止中なら書ける */
    CHECK(rd8(0x59) == 2);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
}

/* FLAGS：bit3（AGC）・bit4（HOME 論理）は書ける。bit5〜7 は 2 */
static void test_flags_agc_home_bits(void)
{
    setup();
    for (uint8_t f = 0; f <= 0x1Fu; f++) {
        CHECK(wr8(0x25, f) == RESULT_OK);
        CHECK(rd8(0x25) == f);
    }
    CHECK(wr8(0x25, 0x1B) == RESULT_OK);
    CHECK(wr8(0x25, 0x38) == RESULT_INVALID);
    CHECK(wr8(0x25, 0x98) == RESULT_INVALID);
    CHECK(wr8(0x25, 0xFF) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    CHECK(rd8(0x25) == 0x1B);
}

/* ---------------------------------------------------------------- P2：AGC（FR-AGC-01〜06） */

/* DISABLED 中に bit3 を書くと即時に端子へ（両方同じレベル）。bit3 以外の変更では端子レベルを変えない */
static void test_agc_write_disabled(void)
{
    setup();
    CHECK(!g_agc);                       /* 既定は OFF（Low） */
    dlog_clear();
    CHECK(wr8(0x25, 0x0A) == RESULT_OK);
    CHECK(g_agc);
    CHECK(rd8(0x25) == 0x0A);
    CHECK(g_dlog[0] == 'A' && strchr(g_dlog, 'a') == NULL);   /* 起床中の DMODE 書き換え（W）が続いてもよい */
    CHECK(wr8(0x25, 0x0B) == RESULT_OK); /* bit3 は変えない */
    CHECK(g_agc);
    CHECK(wr8(0x25, 0x02) == RESULT_OK);
    CHECK(!g_agc);
    CHECK(rd8(0x25) == 0x02);
    CHECK(wr8(0x25, 0x1A) == RESULT_OK); /* bit4 も立てた状態で ON */
    CHECK(g_agc);
}

/* NO_VM・FAULT 中の書き込みも即時 */
static void test_agc_write_no_vm_and_fault(void)
{
    nv_clear();
    g_vm_mv = 24000;
    g_awake = false;
    app_init();                          /* tick しない: NO_VM のまま */
    CHECK(rd8(R_STATE) == APP_NO_VM);
    CHECK(wr8(0x25, 0x0A) == RESULT_OK);
    CHECK(g_agc);
    CHECK(wr8(0x25, 0x02) == RESULT_OK);
    CHECK(!g_agc);

    setup();
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    app_on_driver_fault_isr(DRV_FAULT_ISD);
    tick1(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(wr8(0x25, 0x0A) == RESULT_OK);
    CHECK(g_agc);
    CHECK(wr8(0x25, 0x02) == RESULT_OK);
    CHECK(!g_agc);
}

/* ENABLED 中に bit3 を変える書き込みは FLAGS 全体を反映せず 1。端子も設定も変わらない */
static void test_agc_write_enabled_rejected(void)
{
    for (int on = 0; on <= 1; on++) {
        setup();
        CHECK(wr8(0x25, on ? 0x0A : 0x02) == RESULT_OK);
        CHECK(g_agc == (on != 0));
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        uint8_t keep = rd8(0x25);
        unsigned calls = g_agc_calls;
        uint8_t st = rd8(R_CFG_STATUS);
        /* bit3 だけ反転、bit3 と bit0 を同時に変更（bit0 も反映されないこと） */
        CHECK(wr8(0x25, (uint8_t)(keep ^ 0x08)) == RESULT_REJECTED);
        CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
        CHECK(rd8(0x25) == keep);
        CHECK(wr8(0x25, (uint8_t)(keep ^ 0x09)) == RESULT_REJECTED);
        CHECK(rd8(0x25) == keep);
        CHECK(g_agc == (on != 0));
        CHECK(g_agc_calls == calls);
        CHECK(rd8(R_CFG_STATUS) == st);
        /* bit3 を変えない FLAGS の書き込みは受け付け、端子には触れない */
        CHECK(wr8(0x25, (uint8_t)(keep ^ 0x01)) == RESULT_OK);
        CHECK(rd8(0x25) == (uint8_t)(keep ^ 0x01));
        CHECK(g_agc == (on != 0));
        CHECK(g_agc_calls == calls);
        /* 励磁 OFF になれば書ける */
        CHECK(wr8(0x50, CMD_DISABLE) == RESULT_OK);
        CHECK(wr8(0x25, (uint8_t)(keep ^ 0x08)) == RESULT_OK);
        CHECK(g_agc == (on == 0));
    }
}

/* ENABLED 中の FACTORY：RAM の設定は変わるが端子は変えず、DISABLE（EN=Low）／FAULT で反映する */
static void test_agc_factory_while_enabled(void)
{
    setup();
    CHECK(wr8(0x25, 0x0A) == RESULT_OK);   /* AGC ON（DISABLED 中なので即時） */
    CHECK(g_agc);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    dlog_clear();
    CHECK(wr8(0x50, CMD_FACTORY_SETTINGS) == RESULT_OK);   /* 励磁したままの停止で受け付ける */
    CHECK(rd8(0x25) == 0x02);              /* 設定は工場出荷値（AGC OFF）になる */
    CHECK(g_agc);                          /* 端子は変えない */
    CHECK(strchr(g_dlog, 'a') == NULL && strchr(g_dlog, 'A') == NULL);
    CHECK(rd8(R_STATE) == APP_ENABLED);

    dlog_clear();
    CHECK(wr8(0x50, CMD_DISABLE) == RESULT_OK);
    CHECK(!g_agc);                         /* EN=Low になったときに反映 */
    CHECK(strcmp(g_dlog, "Da") == 0);      /* 励磁 OFF の後に AGC を変える */

    /* FAULT への遷移で反映（LO 割り込みは EN=Low にするだけで、main 側の enter_fault で反映） */
    setup();
    CHECK(wr8(0x25, 0x0A) == RESULT_OK);
    CHECK(g_agc);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    CHECK(wr8(0x50, CMD_FACTORY_SETTINGS) == RESULT_OK);
    CHECK(g_agc);
    app_on_driver_fault_isr(DRV_FAULT_OPD);
    CHECK(g_agc);
    tick1(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(!g_agc);
}

/* ENABLED 中の LOAD：RAM の設定は保存値の AGC になるが、端子は DISABLE で反映 */
static void test_agc_load_while_enabled(void)
{
    for (int saved = 0; saved <= 1; saved++) {
        nv_clear();
        settings_t t;
        settings_defaults(&t);
        t.flags = saved ? 0x0A : 0x02;
        nv_put(&t);
        boot();
        CHECK((rd8(R_CFG_STATUS) & 0x01) != 0);   /* 起動時に保存設定を読み込んだ */
        CHECK(g_agc == (saved != 0));
        CHECK(wr8(0x25, saved ? 0x02 : 0x0A) == RESULT_OK);   /* DISABLED 中に反対にする（即時） */
        CHECK(g_agc == (saved == 0));
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        dlog_clear();
        CHECK(wr8(0x50, CMD_LOAD_SETTINGS) == RESULT_OK);
        CHECK(rd8(0x25) == (saved ? 0x0A : 0x02));
        CHECK(g_agc == (saved == 0));                    /* 端子は変えない */
        CHECK(strchr(g_dlog, 'a') == NULL && strchr(g_dlog, 'A') == NULL);
        CHECK(wr8(0x50, CMD_DISABLE) == RESULT_OK);
        CHECK(g_agc == (saved != 0));
    }
    /* DISABLED 中の LOAD は即時 */
    nv_clear();
    settings_t t;
    settings_defaults(&t);
    t.flags = 0x0A;
    nv_put(&t);
    boot();
    CHECK(wr8(0x25, 0x02) == RESULT_OK);
    CHECK(!g_agc);
    CHECK(wr8(0x50, CMD_LOAD_SETTINGS) == RESULT_OK);
    CHECK(g_agc);
}

/* 起動・スタンバイ解除：drv_wake より前に保存値の AGC を端子へ出す（FR-AGC-03） */
static void test_agc_before_wake(void)
{
    for (int saved = 0; saved <= 1; saved++) {
        nv_clear();
        settings_t t;
        settings_defaults(&t);
        t.flags = saved ? 0x0A : 0x02;
        nv_put(&t);
        boot();
        CHECK(rd8(R_STATE) == APP_DISABLED);
        CHECK(g_agc == (saved != 0));
        CHECK(strcmp(g_dlog, saved ? "AW" : "aW") == 0);   /* 設定読み込み → AGC → 起床 */

        /* VM 喪失：EN=Low の後、スタンバイの前に AGC を出す。復帰で再び AGC → 起床 */
        dlog_clear();
        g_vm_mv = 0;
        tick10(3);
        CHECK(rd8(R_STATE) == APP_NO_VM);
        CHECK(strcmp(g_dlog, saved ? "DAZ" : "DaZ") == 0);
        dlog_clear();
        g_vm_mv = 24000;
        tick10(6);
        CHECK(rd8(R_STATE) == APP_DISABLED);
        CHECK(strcmp(g_dlog, saved ? "AW" : "aW") == 0);

        /* FAULT → CLEAR_FAULT のスタンバイ解除 */
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        app_on_driver_fault_isr(DRV_FAULT_TSD);
        tick1(1);
        CHECK(rd8(R_STATE) == APP_FAULT);
        dlog_clear();
        CHECK(wr8(0x50, CMD_CLEAR_FAULT) == RESULT_OK);
        CHECK(strcmp(g_dlog, saved ? "AW" : "aW") == 0);
        CHECK(g_agc == (saved != 0));
    }
    /* 保存設定なし：OFF で起動 */
    setup();
    CHECK(!g_agc);
    CHECK(strcmp(g_dlog, "aW") == 0);
}

/* setup() の後、前のテストが残した FAULT レジスタ（app_init は消さない）を 0 にして DISABLED に戻す */
static void setup_clean_fault(void)
{
    setup();
    if (rd8(R_FAULT) != 0) {
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        app_on_driver_fault_isr(DRV_FAULT_TSD);
        tick1(1);
        CHECK(wr8(0x50, CMD_CLEAR_FAULT) == RESULT_OK);
    }
    CHECK(rd8(R_FAULT) == 0);
    CHECK(rd8(R_STATE) == APP_DISABLED);
}

/* AGC の ON/OFF で LO 異常の検出・保護の動作は変わらない（FR-AGC-06） */
static void test_agc_does_not_change_fault_handling(void)
{
    for (int on = 0; on <= 1; on++) {
        /* LO 割り込み（ISD）→ FAULT、パルス即停止 */
        setup_clean_fault();
        CHECK(wr8(0x25, on ? 0x0A : 0x02) == RESULT_OK);
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        unsigned arm = g_arm_calls;
        CHECK(wr8(0x25, on ? 0x0B : 0x03) == RESULT_OK);   /* FLAGS の書き込みは LO 割り込みの許可に触れない */
        CHECK(g_arm_calls == arm);
        g_calls_n = 0;
        g_calls[0] = 0;
        app_on_driver_fault_isr(DRV_FAULT_ISD);
        tick1(1);
        CHECK(rd8(R_STATE) == APP_FAULT);
        CHECK(rd8(R_FAULT) == DRV_FAULT_ISD);
        CHECK(strchr(g_calls, 'E') != NULL);

        /* LO のポーリング（割り込みの取りこぼし）→ OPD */
        setup_clean_fault();
        CHECK(wr8(0x25, on ? 0x0A : 0x02) == RESULT_OK);
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        tick1(8);                                          /* LO_ARM_DELAY_MS 後にアーム */
        CHECK(rd8(R_STATE) == APP_ENABLED);
        g_lo_fault = DRV_FAULT_OPD;
        tick1(1);
        CHECK(rd8(R_STATE) == APP_FAULT);
        CHECK(rd8(R_FAULT) == DRV_FAULT_OPD);
        g_lo_fault = DRV_FAULT_NONE;

        /* LO 異常がなければ AGC ON でも ENABLED のまま */
        setup_clean_fault();
        CHECK(wr8(0x25, on ? 0x0A : 0x02) == RESULT_OK);
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        tick1(20);
        CHECK(rd8(R_STATE) == APP_ENABLED);
        CHECK(rd8(R_FAULT) == 0);
    }
}

/* ---------------------------------------------------------------- P2：J10 の切り替え・ENC・HOME（3.12 節、E3・E4） */

#define R_STATUS  0x06
#define R_INPUT   0x1E

static uint32_t pin_moder(unsigned pin) { return (g_gpioa.MODER >> (pin * 2u)) & 3u; }
static uint32_t pin_pupdr(unsigned pin) { return (g_gpioa.PUPDR >> (pin * 2u)) & 3u; }
static uint32_t pin_afr(unsigned pin) { return (g_gpioa.AFR[pin >> 3] >> ((pin & 7u) * 4u)) & 0xFu; }

/* PA15（HOME1）・PA1（HOME2）の入力レベルを直接設定する */
static void set_levels(bool l1, bool l2)
{
    g_gpioa.IDR = (l1 ? GPIO_PIN_15 : 0u) | (l2 ? GPIO_PIN_1 : 0u);
}

/* アクティブ Low（FLAGS bit4 = 0）で、a1 / a2 が true の入力を作動（Low）にする */
static void home_pins(bool a1, bool a2)
{
    set_levels(!a1, !a2);
}

static void calls_clear(void)
{
    g_calls_n = 0;
    g_calls[0] = 0;
}

/* ENABLED・J10_MODE=2・電流切替待ちが済んだ状態。sim = true なら起動待ち→出力中の遷移を模擬する */
static void to_home_ready(bool sim)
{
    to_enabled();
    CHECK(wr8(0x59, 2) == RESULT_OK);
    g_sim = sim;
    home_pins(false, false);
    tick1(10);
    CHECK(rd8(R_INPUT) == 0);
    calls_clear();
}

/* 起動時に保存設定の J10_MODE が端子へ反映される（設定を読み込んでから設定。FR-J10-01） */
static void test_j10_applied_at_boot(void)
{
    settings_t s;
    for (uint8_t m = 0; m <= 2; m++) {
        settings_defaults(&s);
        s.j10_mode = m;
        nv_put(&s);
        g_tim2.CNT = 0x55;
        boot();
        CHECK(rd8(0x59) == m);
        if (m == 0) {
            CHECK(pin_moder(15) == 3u && pin_moder(1) == 3u);
            CHECK(pin_pupdr(15) == 0u && pin_pupdr(1) == 0u);
            CHECK(g_tim2_clk == 0);
        } else if (m == 1) {
            CHECK(pin_moder(15) == 2u && pin_moder(1) == 2u);
            CHECK(pin_afr(15) == 1u && pin_afr(1) == 1u);
            CHECK(pin_pupdr(15) == 1u && pin_pupdr(1) == 1u);
            CHECK((g_tim2.CR1 & TIM_CR1_CEN) != 0u && (g_tim2.SMCR & 7u) == 3u);
            CHECK(rd32(0x5C) == 0u);   /* 起動時に 0 */
        } else {
            CHECK(pin_moder(15) == 0u && pin_moder(1) == 0u);
            CHECK(pin_pupdr(15) == 1u && pin_pupdr(1) == 1u);
            CHECK((g_tim2.CR1 & TIM_CR1_CEN) == 0u);
        }
    }
    /* 保存設定なしの既定（J10_MODE=0）でもアナログに設定する */
    g_gpioa.MODER = 0;
    setup();
    CHECK(rd8(0x59) == 0);
    CHECK(pin_moder(15) == 3u && pin_moder(1) == 3u);
}

/* J10_MODE の書き込みで即時に端子が切り替わる（FR-J10-02）。範囲外は反映しない */
static void test_j10_mode_write_switches_pins(void)
{
    setup();
    CHECK(wr8(0x59, 1) == RESULT_OK);
    CHECK(pin_moder(15) == 2u && pin_afr(15) == 1u && pin_afr(1) == 1u && (g_tim2.CR1 & TIM_CR1_CEN) != 0u);
    CHECK(wr8(0x59, 2) == RESULT_OK);
    CHECK(pin_moder(15) == 0u && pin_moder(1) == 0u && pin_pupdr(15) == 1u);
    CHECK((g_tim2.CR1 & TIM_CR1_CEN) == 0u && g_tim2_clk == 0);
    CHECK(wr8(0x59, 3) == RESULT_INVALID);
    CHECK(pin_moder(15) == 0u);                  /* 反映しない */
    CHECK(wr8(0x59, 0) == RESULT_OK);
    CHECK(pin_moder(15) == 3u && pin_moder(1) == 3u && pin_pupdr(15) == 0u);

    /* 保存設定への LOAD でも反映する */
    settings_t s;
    settings_defaults(&s);
    s.j10_mode = 2;
    nv_put(&s);
    CHECK(wr8(0x50, CMD_LOAD_SETTINGS) == RESULT_OK);
    CHECK(rd8(0x59) == 2 && pin_moder(15) == 0u && pin_pupdr(15) == 1u);
    /* FACTORY で既定（0）に戻ると端子もアナログへ */
    CHECK(wr8(0x50, CMD_FACTORY_SETTINGS) == RESULT_OK);
    CHECK(rd8(0x59) == 0 && pin_moder(15) == 3u);
}

/* ENC_COUNT（0x5C）: モード 1 なら TIM2->CNT を符号付き 32bit で。それ以外は 0（FR-ENC-03、FR-J10-03） */
static void test_enc_count_register(void)
{
    setup();
    g_tim2.CNT = 0x1234;                         /* モード 0 では 0 */
    CHECK(rd32(0x5C) == 0u);
    CHECK(wr8(0x59, 1) == RESULT_OK);
    CHECK(rd32(0x5C) == 0u);                     /* 切り替え直後は 0 */
    g_tim2.CNT = 1000;
    CHECK(rd32(0x5C) == 1000u);
    g_tim2.CNT = 0xFFFFFFF6u;
    CHECK((int32_t)rd32(0x5C) == -10);
    uint8_t b[4];
    app_reg_read(0x5C, 4, b);                    /* リトルエンディアン */
    CHECK(b[0] == 0xF6 && b[1] == 0xFF && b[2] == 0xFF && b[3] == 0xFF);
    CHECK(wr8(0x59, 2) == RESULT_OK);
    CHECK(rd32(0x5C) == 0u);                     /* モード 2 では 0 */
    CHECK(wr8(0x59, 0) == RESULT_OK);
    CHECK(rd32(0x5C) == 0u);
}

/* INPUT_STATUS bit0〜1: J10_MODE=2 のとき確定した作動状態。論理は FLAGS bit4（FR-HOME-02）。他のモードは 0 */
static void test_input_status_bits(void)
{
    setup();
    CHECK(wr8(0x59, 2) == RESULT_OK);
    home_pins(false, false);
    tick1(3);
    CHECK(rd8(R_INPUT) == 0);

    home_pins(true, false);                      /* HOME1 作動（Low） */
    tick1(1);
    CHECK(rd8(R_INPUT) == 0);                    /* 1 回目では確定しない */
    tick1(1);
    CHECK(rd8(R_INPUT) == 0x01);
    home_pins(true, true);
    tick1(2);
    CHECK(rd8(R_INPUT) == 0x03);
    home_pins(false, true);
    tick1(2);
    CHECK(rd8(R_INPUT) == 0x02);
    home_pins(false, false);
    tick1(2);
    CHECK(rd8(R_INPUT) == 0x00);

    /* FLAGS bit4 = 1: アクティブ High（High が作動）。両入力共通 */
    CHECK(wr8(0x25, 0x12) == RESULT_OK);
    set_levels(false, false);
    tick1(3);
    CHECK(rd8(R_INPUT) == 0x00);                 /* 全入力 Low → 非作動 */
    set_levels(true, false);
    tick1(2);
    CHECK(rd8(R_INPUT) == 0x01);
    set_levels(false, true);
    tick1(2);
    CHECK(rd8(R_INPUT) == 0x02);
    set_levels(true, true);
    tick1(2);
    CHECK(rd8(R_INPUT) == 0x03);

    /* モード 0・1 では入力が作動レベルでも 0 */
    CHECK(wr8(0x59, 0) == RESULT_OK);
    set_levels(false, false);
    CHECK(wr8(0x25, 0x02) == RESULT_OK);
    home_pins(true, true);
    tick1(4);
    CHECK(rd8(R_INPUT) == 0);
    CHECK(wr8(0x59, 1) == RESULT_OK);
    tick1(4);
    CHECK(rd8(R_INPUT) == 0);
}

/* 1 ms のグリッチ（1 サンプルだけの変化）では確定しない */
static void test_input_status_glitch(void)
{
    setup();
    CHECK(wr8(0x59, 2) == RESULT_OK);
    home_pins(false, false);
    tick1(3);
    home_pins(true, false);
    tick1(1);
    home_pins(false, false);
    tick1(3);
    CHECK(rd8(R_INPUT) == 0);
}

/* 進行方向側のリミットが作動したら ESTOP（励磁は維持、FAULT にしない）、INPUT_STATUS bit5=1（FR-HOME-03）。
 * 入力の確定と同じ 1 ms の周期処理の中で止める */
static void test_limit_stop_directions(void)
{
    for (int pass = 0; pass < 2; pass++) {
        /* pass 1 では FLAGS bit0（方向反転）を立てる。進行方向は POSITION の増減で判定するので結果は同じ */
        for (int side = 1; side >= -1; side -= 2) {
            to_home_ready(false);
            if (pass == 1) {
                CHECK(wr8(0x25, 0x03) == RESULT_OK);
            }
            dlog_clear();
            calls_clear();
            g_running = true;
            g_dir = (int8_t)side;
            tick1(3);
            CHECK(strchr(g_calls, 'E') == NULL);

            /* 進行方向と反対側の入力が作動しても止めない */
            home_pins(side < 0, side > 0);
            tick1(4);
            CHECK(strchr(g_calls, 'E') == NULL);
            CHECK((rd8(R_INPUT) & 0x20) == 0);

            /* 進行方向側が作動: 確定した tick の中で止まる */
            home_pins(false, false);
            tick1(2);
            home_pins(side > 0, side < 0);
            tick1(1);
            CHECK(strchr(g_calls, 'E') == NULL);   /* まだ確定していない */
            tick1(1);
            CHECK((rd8(R_INPUT) & (side > 0 ? 0x01 : 0x02)) != 0);   /* この tick で確定 */
            CHECK(strchr(g_calls, 'E') != NULL);                      /* 同じ tick で ESTOP */
            CHECK((rd8(R_INPUT) & 0x20) != 0);                        /* bit5 */
            CHECK(rd8(R_STATE) == APP_ENABLED);                       /* FAULT にしない */
            CHECK(rd8(R_FAULT) == 0);
            CHECK(strchr(g_dlog, 'D') == NULL);                       /* 励磁は維持 */
            CHECK((rd8(R_INPUT) & 0x1C) == 0);                        /* 原点復帰ではない（bit2〜4） */
        }
    }
}

/* モード 2 以外、パルス停止中、入力が非作動なら止めない */
static void test_limit_stop_conditions(void)
{
    /* 停止中に作動しても ESTOP は呼ばない（bit5 も立てない） */
    to_home_ready(false);
    home_pins(true, true);
    tick1(4);
    CHECK(rd8(R_INPUT) == 0x03);
    CHECK(strchr(g_calls, 'E') == NULL);

    /* モード 0 / 1 では入力が作動レベルでもリミット停止しない */
    for (uint8_t m = 0; m <= 1; m++) {
        to_home_ready(false);
        CHECK(wr8(0x59, m) == RESULT_OK);
        calls_clear();
        g_running = true;
        g_dir = 1;
        home_pins(true, true);
        tick1(5);
        CHECK(strchr(g_calls, 'E') == NULL);
        CHECK((rd8(R_INPUT) & 0x20) == 0);
    }
}

/* 作動しているリミット側への MOVE_ABS・MOVE_REL・RUN_SPEED は CMD_RESULT=1。反対側と、方向のない指令は受け付ける（FR-HOME-04） */
static void test_move_rejected_at_limit(void)
{
    for (int side = 1; side >= -1; side -= 2) {
        to_home_ready(false);
        g_pos = 1000;
        home_pins(side > 0, side < 0);           /* side=+1: HOME1 作動、side=-1: HOME2 作動 */
        tick1(3);
        CHECK(rd8(R_INPUT) == (side > 0 ? 0x01 : 0x02));
        calls_clear();
        const int32_t dn = side * 100;           /* リミット側へ */
        const int32_t up = -side * 100;          /* 反対側へ */

        CHECK(wr32(0x40, (uint32_t)(1000 + dn)) == RESULT_REJECTED);   /* MOVE_ABS: 目標 − 現在位置の符号 */
        CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
        CHECK(wr32(0x44, (uint32_t)dn) == RESULT_REJECTED);
        CHECK(wr32(0x48, (uint32_t)dn) == RESULT_REJECTED);
        CHECK(g_calls_n == 0u);                  /* 何も実行していない */

        CHECK(wr32(0x40, (uint32_t)(1000 + up)) == RESULT_OK);
        CHECK(g_to == 1000 + up);
        CHECK(wr32(0x44, (uint32_t)up) == RESULT_OK);
        CHECK(g_by == up);
        CHECK(wr32(0x48, (uint32_t)up) == RESULT_OK);
        CHECK(g_run == up);

        /* 方向のない指令（現在位置への MOVE_ABS、0 の MOVE_REL、停止指令の RUN_SPEED=0）は受け付ける */
        CHECK(wr32(0x40, 1000) == RESULT_OK);
        CHECK(wr32(0x44, 0) == RESULT_OK);
        CHECK(wr32(0x48, 0) == RESULT_OK);
        CHECK(g_run == 0);
    }
    /* モード 0 では入力が作動レベルでも拒否しない */
    to_home_ready(false);
    CHECK(wr8(0x59, 0) == RESULT_OK);
    home_pins(true, true);
    tick1(3);
    CHECK(wr32(0x40, 100) == RESULT_OK);
    CHECK(wr32(0x48, (uint32_t)-100) == RESULT_OK);
}

/* MOVE_ABS の方向は停止中の現在位置との差。負の位置・32bit の端でも符号を誤らない */
static void test_move_abs_direction_uses_position(void)
{
    to_home_ready(false);
    g_pos = -500;
    home_pins(false, true);                      /* HOME2（− 側）作動 */
    tick1(3);
    CHECK(wr32(0x40, (uint32_t)-501) == RESULT_REJECTED);   /* −500 → −501 は − 方向 */
    CHECK(wr32(0x40, (uint32_t)-499) == RESULT_OK);          /* + 方向 */
    CHECK(wr32(0x40, 0) == RESULT_OK);
    g_pos = INT32_MAX - 5;
    home_pins(true, false);                      /* HOME1（+ 側）作動 */
    tick1(3);
    CHECK(wr32(0x40, (uint32_t)INT32_MAX) == RESULT_REJECTED);
    CHECK(wr32(0x40, (uint32_t)INT32_MIN) == RESULT_OK);
    g_pos = INT32_MIN + 5;
    home_pins(false, true);
    tick1(3);
    CHECK(wr32(0x40, (uint32_t)INT32_MIN) == RESULT_REJECTED);
    CHECK(wr32(0x40, (uint32_t)INT32_MAX) == RESULT_OK);
}

/* ジョグ（SWITCH1 = +、SWITCH2 = −）: 作動中のリミット側は CMD_RESULT=1 で動かさない。反対側は動かす */
static void test_jog_at_limit(void)
{
    /* HOME1（+ 側）作動中の SWITCH1（+）は拒否 */
    to_home_ready(false);
    home_pins(true, false);
    tick1(3);
    CHECK(wr16(0x5A, 800) == RESULT_OK);         /* CMD_RESULT を 0 にしておく */
    g_sw1 = true;
    tick1(1);
    CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
    CHECK(strchr(g_calls, 'R') == NULL);
    CHECK(wr16(0x5A, 800) == RESULT_OK);
    tick1(3);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);       /* 押している間、毎 tick 結果を上書きしない */
    g_sw1 = false;
    tick1(2);
    CHECK(strchr(g_calls, 'S') == NULL);         /* 動かしていないので離しても停止指令は出さない */

    /* 同じ状態で SWITCH2（−）は動く */
    g_sw2 = true;
    tick1(1);
    CHECK(strchr(g_calls, 'R') != NULL);
    CHECK(g_run == -1600);
    g_sw2 = false;
    tick1(1);
    CHECK(strchr(g_calls, 'S') != NULL);         /* 離すと減速停止 */

    /* HOME2（− 側）作動中の SWITCH2（−）は拒否、SWITCH1（+）は動く */
    to_home_ready(false);
    home_pins(false, true);
    tick1(3);
    CHECK(wr16(0x5A, 800) == RESULT_OK);
    g_sw2 = true;
    tick1(1);
    CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
    CHECK(strchr(g_calls, 'R') == NULL);
    g_sw2 = false;
    tick1(1);
    g_sw1 = true;
    tick1(1);
    CHECK(g_run == 1600);
    g_sw1 = false;
    tick1(1);
}

/* INPUT_STATUS bit5 は次に受け付けた移動指令で 0。拒否された指令・停止指令では 0 にならない（FR-HOME-03・04） */
static void test_limit_flag_cleared_by_accepted_move(void)
{
    for (int cmd = 0; cmd < 5; cmd++) {
        to_home_ready(false);
        g_pos = 0;
        g_running = true;
        g_dir = 1;
        home_pins(true, false);
        tick1(3);
        CHECK((rd8(R_INPUT) & 0x20) != 0);       /* リミット停止 */
        g_running = false;

        CHECK(wr32(0x44, 10) == RESULT_REJECTED); /* 拒否された指令では消えない */
        CHECK((rd8(R_INPUT) & 0x20) != 0);
        CHECK(wr32(0x48, 0) == RESULT_OK);        /* 停止指令（RUN_SPEED=0）も移動指令ではない */
        CHECK((rd8(R_INPUT) & 0x20) != 0);
        CHECK(wr8(0x50, CMD_STOP) == RESULT_OK);
        CHECK((rd8(R_INPUT) & 0x20) != 0);

        switch (cmd) {
        case 0: CHECK(wr32(0x40, (uint32_t)-100) == RESULT_OK); break;   /* MOVE_ABS */
        case 1: CHECK(wr32(0x44, (uint32_t)-100) == RESULT_OK); break;   /* MOVE_REL */
        case 2: CHECK(wr32(0x48, (uint32_t)-100) == RESULT_OK); break;   /* RUN_SPEED */
        case 3:                                                           /* ジョグ（SWITCH2） */
            g_sw2 = true;
            tick1(1);
            g_sw2 = false;
            break;
        default:                                                          /* 入力が解除されたあとの + 方向の指令 */
            home_pins(false, false);
            tick1(3);
            CHECK(wr32(0x44, 100) == RESULT_OK);
            break;
        }
        CHECK((rd8(R_INPUT) & 0x20) == 0);
    }
}

/* bit5=1 の状態で原点復帰を受け付けると bit5 が 0 になる。拒否された原点復帰では消えない */
static void test_home_start_clears_limit_flag(void)
{
    for (int side = 1; side >= -1; side -= 2) {
        to_home_ready(true);
        g_running = true;
        g_dir = (int8_t)side;
        home_pins(side > 0, side < 0);
        tick1(3);
        CHECK((rd8(R_INPUT) & 0x20) != 0);
        g_running = false;
        g_pending = true;                         /* 起動待ちがあると拒否される */
        CHECK(wr8(0x50, side > 0 ? CMD_HOME_POS : CMD_HOME_NEG) == RESULT_REJECTED);
        CHECK((rd8(R_INPUT) & 0x20) != 0);
        g_pending = false;
        CHECK(wr8(0x50, side > 0 ? CMD_HOME_POS : CMD_HOME_NEG) == RESULT_OK);
        CHECK((rd8(R_INPUT) & 0x20) == 0);
        CHECK((rd8(R_INPUT) & 0x04) != 0);
    }
}

/* HOME_NEG / HOME_POS の受け付け条件: ENABLED・停止中・J10_MODE=2 のときだけ（FR-HOME-05） */
static void test_home_command_conditions(void)
{
    for (uint8_t c = CMD_HOME_NEG; c <= CMD_HOME_POS; c++) {
        /* DISABLED */
        setup();
        CHECK(wr8(0x59, 2) == RESULT_OK);
        CHECK(wr8(0x50, c) == RESULT_REJECTED);
        CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
        CHECK(rd8(R_INPUT) == 0);
        /* ENABLED だが J10_MODE が 0 / 1 */
        for (uint8_t m = 0; m <= 1; m++) {
            to_home_ready(true);
            CHECK(wr8(0x59, m) == RESULT_OK);
            CHECK(wr8(0x50, c) == RESULT_REJECTED);
            CHECK(rd8(R_INPUT) == 0);
            CHECK(g_calls_n == 0u);
        }
        /* パルス出力中・起動待ち */
        to_home_ready(true);
        g_running = true;
        CHECK(wr8(0x50, c) == RESULT_REJECTED);
        g_running = false;
        g_pending = true;
        CHECK(wr8(0x50, c) == RESULT_REJECTED);
        g_pending = false;
        CHECK(g_calls_n == 0u);
        /* 受け付ける */
        CHECK(wr8(0x50, c) == RESULT_OK);
        CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
        CHECK((rd8(R_INPUT) & 0x1C) == 0x04);    /* bit2=1、bit3=0、bit4=0 */
        CHECK((rd8(R_STATUS) & 0x01) != 0);      /* MOVING */
        CHECK(g_run == (c == CMD_HOME_POS ? 800 : -800));
        /* 原点復帰中の再指令は受け付けない */
        CHECK(wr8(0x50, CMD_HOME_NEG) == RESULT_REJECTED);
        CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_REJECTED);
    }
    /* FAULT 中 */
    setup();
    CHECK(wr8(0x59, 2) == RESULT_OK);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    app_on_driver_fault_isr(DRV_FAULT_TSD);
    tick1(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_REJECTED);
}

/* HOME_SPEED は最高速度を超えるなら最高速度、START_SPEED は HOME_SPEED を超えるなら HOME_SPEED（FR-HOME-05） */
static void test_home_speeds(void)
{
    to_home_ready(true);
    CHECK(wr16(0x5A, 5000) == RESULT_OK);        /* 最高速度 3200 を超える */
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    CHECK(g_run == 3200);

    to_home_ready(true);
    CHECK(wr16(0x5A, 1500) == RESULT_OK);
    CHECK(wr8(0x50, CMD_HOME_NEG) == RESULT_OK);
    CHECK(g_run == -1500);

    /* すでに作動中: 戻りは START_SPEED（200）。HOME_SPEED 100 より大きいので 100 に制限 */
    to_home_ready(true);
    CHECK(wr16(0x5A, 100) == RESULT_OK);
    home_pins(true, false);
    tick1(3);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    CHECK(g_run == -100);
}

/* 原点復帰の一連の動作（side = +1: HOME_POS・HOME1、side = -1: HOME_NEG・HOME2）。FR-HOME-05・06・07、試験 36 */
static void run_home_sequence(int side)
{
    to_home_ready(true);
    g_pos = 123;
    CHECK(wr8(0x50, side > 0 ? CMD_HOME_POS : CMD_HOME_NEG) == RESULT_OK);
    CHECK(g_run == side * 800);                   /* (1) 指定側へ HOME_SPEED */
    CHECK((rd8(R_STATUS) & 0x01) != 0);           /* 起動待ちでも MOVING */
    tick1(3);                                     /* 起動して移動中 */
    CHECK(g_running && g_dir == side);
    CHECK((rd8(R_STATUS) & 0x01) != 0);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x04);

    /* (2) 指定側が作動（確定の tick）で即停止。bit5（リミット停止）は立てない */
    g_pos = 123 + side * 400;
    home_pins(side > 0, side < 0);
    tick1(1);
    CHECK(strcmp(g_calls, "R") == 0);
    tick1(1);
    CHECK(strcmp(g_calls, "RE") == 0);
    CHECK(!g_running);
    CHECK((rd8(R_INPUT) & 0x20) == 0);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x04);         /* まだ原点復帰中 */
    CHECK((rd8(R_STATUS) & 0x01) != 0);           /* パルスが止まっている間も MOVING */

    /* (3) 停止を確かめて反対方向へ START_SPEED（200） */
    tick1(1);
    CHECK(strcmp(g_calls, "RER") == 0);
    CHECK(g_run == -side * 200);
    CHECK((rd8(R_STATUS) & 0x01) != 0);
    tick1(2);
    CHECK(g_running && g_dir == -side);
    g_pos = 123 + side * 380;                     /* まだ作動のまま動く */
    tick1(3);
    CHECK(strcmp(g_calls, "RER") == 0);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x04);

    /* 非作動の確定の tick で即停止 */
    g_pos = 123 + side * 360;
    home_pins(false, false);
    tick1(1);
    CHECK(strcmp(g_calls, "RER") == 0);
    tick1(1);
    CHECK(strcmp(g_calls, "RERE") == 0);
    CHECK(!g_running);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x04);

    /* (4) POSITION を 0 にして完了: bit2=0、bit3=1 */
    tick1(1);
    CHECK(strcmp(g_calls, "REREP") == 0);
    CHECK(g_setpos_arg == 0 && g_pos == 0);
    CHECK((rd8(R_INPUT) & 0x3C) == 0x08);
    CHECK((rd8(R_STATUS) & 0x01) == 0);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
    tick1(5);
    CHECK(strcmp(g_calls, "REREP") == 0);         /* 完了後は何もしない */
    CHECK((rd8(R_INPUT) & 0x3C) == 0x08);         /* bit3 は保持 */
}

static void test_home_sequence_pos(void) { run_home_sequence(+1); }
static void test_home_sequence_neg(void) { run_home_sequence(-1); }

/* 開始時にすでに指定側が作動中なら (3) から。非作動の確定で停止し POSITION=0 */
static void test_home_start_while_active(void)
{
    for (int side = 1; side >= -1; side -= 2) {
        to_home_ready(true);
        g_pos = 77;
        home_pins(side > 0, side < 0);
        tick1(3);
        CHECK(wr8(0x50, side > 0 ? CMD_HOME_POS : CMD_HOME_NEG) == RESULT_OK);
        CHECK(strcmp(g_calls, "R") == 0);
        CHECK(g_run == -side * 200);              /* 最初から反対方向へ START_SPEED */
        tick1(3);
        CHECK(g_running && g_dir == -side);
        home_pins(false, false);
        tick1(2);
        CHECK(strcmp(g_calls, "RE") == 0);
        tick1(1);
        CHECK(strcmp(g_calls, "REP") == 0);
        CHECK(g_pos == 0);
        CHECK((rd8(R_INPUT) & 0x3C) == 0x08);
    }
}

/* 新しい原点復帰を始めると bit3・bit4 が 0 になる（FR-HOME-06） */
static void test_home_restart_clears_bits(void)
{
    run_home_sequence(+1);
    CHECK((rd8(R_INPUT) & 0x08) != 0);
    CHECK(wr8(0x50, CMD_HOME_NEG) == RESULT_OK);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x04);         /* bit3=0 */
    CHECK(wr8(0x50, CMD_STOP) == RESULT_OK);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);         /* 失敗 bit4=1 */
    g_running = g_pending = false;
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x04);         /* bit4=0 */
}

/* (1) の途中で反対側が作動 → 即停止して失敗（bit2=0、bit4=1） */
static void test_home_fail_opposite(void)
{
    for (int side = 1; side >= -1; side -= 2) {
        to_home_ready(true);
        CHECK(wr8(0x50, side > 0 ? CMD_HOME_POS : CMD_HOME_NEG) == RESULT_OK);
        tick1(3);
        CHECK(g_running);
        home_pins(side < 0, side > 0);            /* 反対側 */
        tick1(2);
        CHECK(strcmp(g_calls, "RE") == 0);
        CHECK(!g_running);
        CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
        CHECK((rd8(R_STATUS) & 0x01) == 0);
        CHECK(rd8(R_STATE) == APP_ENABLED);
        tick1(5);
        CHECK(strcmp(g_calls, "RE") == 0);        /* その後は何もしない */
    }
}

/* (3) で 1 回転分（STEPS_PER_REV × MICROSTEP = 200 × 16 = 3200 step）動いても非作動にならない → 即停止して失敗 */
static void test_home_fail_back_over_one_rev(void)
{
    for (int side = 1; side >= -1; side -= 2) {
        to_home_ready(true);
        g_pos = 5000;
        home_pins(side > 0, side < 0);
        tick1(3);
        CHECK(wr8(0x50, side > 0 ? CMD_HOME_POS : CMD_HOME_NEG) == RESULT_OK);
        tick1(3);
        CHECK(g_running);
        g_pos = 5000 - side * 3199;               /* 1 回転に満たない */
        tick1(3);
        CHECK(strcmp(g_calls, "R") == 0);
        CHECK((rd8(R_INPUT) & 0x1C) == 0x04);
        g_pos = 5000 - side * 3200;               /* 1 回転分 */
        tick1(1);
        CHECK(strcmp(g_calls, "RE") == 0);
        CHECK(!g_running);
        CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
    }
    /* MICROSTEP を変えると上限も変わる（200 × 1 = 200 step） */
    to_home_ready(true);
    CHECK(wr8(0x24, 1) == RESULT_OK);
    g_pos = 0;
    home_pins(true, false);
    tick1(3);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    g_pos = -199;
    tick1(2);
    CHECK((rd8(R_INPUT) & 0x04) != 0);
    g_pos = -200;
    tick1(1);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
}

/* STOP は従来どおり減速停止（stepper_stop）、ESTOP・DISABLE・FAULT は即停止。どれも bit2=0、bit4=1（FR-HOME-06） */
static void test_home_abort_by_commands(void)
{
    /* STOP */
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    CHECK(wr8(0x50, CMD_STOP) == RESULT_OK);
    CHECK(strcmp(g_calls, "RS") == 0);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
    CHECK((rd8(R_STATUS) & 0x01) != 0);           /* 減速中は stepper が出力中なので MOVING */
    g_running = false;
    tick1(3);
    CHECK(strcmp(g_calls, "RS") == 0);            /* 中止後に再起動しない */
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);

    /* ESTOP */
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_NEG) == RESULT_OK);
    tick1(3);
    CHECK(wr8(0x50, CMD_ESTOP) == RESULT_OK);
    CHECK(strcmp(g_calls, "RE") == 0);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
    CHECK((rd8(R_STATUS) & 0x01) == 0);

    /* ブロードキャストの STOP / ESTOP / DISABLE */
    for (uint8_t c = CMD_DISABLE; c <= CMD_ESTOP; c++) {
        to_home_ready(true);
        CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
        tick1(3);
        app_broadcast_command(c);
        CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
        g_running = false;
    }

    /* DISABLE */
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    CHECK(wr8(0x50, CMD_DISABLE) == RESULT_OK);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
    CHECK(strcmp(g_calls, "RE") == 0);

    /* RUN_SPEED=0（減速停止の指令）も中止 */
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    CHECK(wr32(0x48, 0) == RESULT_OK);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
}

/* FAULT（LO 異常・VM 異常）で中止 */
static void test_home_abort_by_fault(void)
{
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(10);
    CHECK(g_running);
    app_on_driver_fault_isr(DRV_FAULT_OPD);
    tick1(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
    CHECK(!g_running);
    CHECK((rd8(R_STATUS) & 0x01) == 0);
    tick1(5);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);

    /* VM 異常（励磁中）→ FAULT でも中止 */
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    g_vm_mv = 0;
    tick10(10);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
    g_vm_mv = 24000;
}

/* 通信タイムアウト（FR-MON-09）で減速停止し、原点復帰も中止（FR-HOME-06） */
static void test_home_abort_by_comm_timeout(void)
{
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    CHECK(g_running);
    CHECK(wr16(0x26, 100) == RESULT_OK);          /* comm_last_request_ms は 0 で固定 → すでに超過 */
    tick1(1);
    CHECK(strcmp(g_calls, "RS") == 0);            /* 減速停止 */
    CHECK((rd8(R_INPUT) & 0x1C) == 0x10);
    g_running = false;
    tick1(3);
    CHECK(strcmp(g_calls, "RS") == 0);
}

/* 原点復帰中（各段の切り替えでパルスが止まる間も含む）は移動指令・ジョグ・「停止中のみ」の操作を拒否する */
static void test_home_rejects_operations(void)
{
    for (int stage = 0; stage < 2; stage++) {
        to_home_ready(true);
        g_pos = 0;
        CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
        tick1(3);
        if (stage == 1) {
            /* 指定側の作動で ESTOP した直後: パルスが止まっているが原点復帰中 */
            home_pins(true, false);
            tick1(2);
            CHECK(!g_running && !g_pending);
            CHECK((rd8(R_INPUT) & 0x04) != 0);
        }
        calls_clear();
        CHECK(wr32(0x40, 100) == RESULT_REJECTED);
        CHECK(wr32(0x40, (uint32_t)-100) == RESULT_REJECTED);
        CHECK(wr32(0x44, 100) == RESULT_REJECTED);
        CHECK(wr32(0x44, (uint32_t)-100) == RESULT_REJECTED);
        CHECK(wr32(0x48, 500) == RESULT_REJECTED);
        CHECK(wr32(0x48, (uint32_t)-500) == RESULT_REJECTED);
        CHECK(g_calls_n == 0u);
        CHECK((rd8(R_INPUT) & 0x04) != 0);        /* 拒否は原点復帰に影響しない */

        g_sw1 = true;                             /* ジョグ */
        tick1(1);
        CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
        g_sw1 = false;
        tick1(1);
        g_sw2 = true;
        tick1(1);
        CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
        g_sw2 = false;
        tick1(1);
        CHECK(strchr(g_calls, 'S') == NULL);      /* 拒否したジョグの解除で停止指令を出さない */

        CHECK(wr8(0x59, 0) == RESULT_REJECTED);   /* J10_MODE */
        CHECK(rd8(0x59) == 2);
        CHECK(wr8(0x59, 1) == RESULT_REJECTED);
        CHECK(wr32(0x4C, 5) == RESULT_REJECTED);  /* SET_POSITION */
        CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_REJECTED);
        CHECK(wr8(0x50, CMD_SAVE_SETTINGS) == RESULT_REJECTED);
        CHECK(wr8(0x50, CMD_LOAD_SETTINGS) == RESULT_REJECTED);
        CHECK(wr8(0x50, CMD_FACTORY_SETTINGS) == RESULT_REJECTED);
        CHECK(wr8(0x50, CMD_RESET_ELEC_ANGLE) == RESULT_REJECTED);
        CHECK(wr8(0x24, 8) == RESULT_REJECTED);   /* MICROSTEP */
        CHECK(strchr(g_calls, 'P') == NULL);
        CHECK(wr16(0x5A, 400) == RESULT_OK);      /* 設定値のうち停止中のみでないものは書ける */
        CHECK((rd8(R_INPUT) & 0x1C) == 0x04);
    }
}

/* 原点復帰の完了で POSITION を再定義するので、起動後に最初にセンサが有効になっても自動 SYNC しない（FR-HOME-07、FR-POS-09） */
static void test_home_blocks_auto_sync(void)
{
    /* 対照: 動かしていなければ、センサが有効になった時点で自動 SYNC（stepper_set_position）する */
    setup();
    calls_clear();
    g_pos_valid = true;
    tick10(1);
    CHECK(strchr(g_calls, 'P') != NULL);

    /* 原点復帰を完了させてからセンサが有効になる → 自動 SYNC しない */
    to_home_ready(true);
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    home_pins(true, false);
    tick1(2);
    tick1(1);
    tick1(3);
    home_pins(false, false);
    tick1(3);
    CHECK((rd8(R_INPUT) & 0x1C) == 0x08);
    CHECK(strcmp(g_calls, "REREP") == 0);
    CHECK(g_touched);
    g_pos_valid = true;
    tick10(3);
    CHECK(strcmp(g_calls, "REREP") == 0);         /* 追加の P（SYNC）なし */
    CHECK(g_pos == 0);
}

/* ================================================================ 要件に対する追加試験（FR-MON・FR-COM-10・FR-POS・FR-DRV・FR-UI） */

/* app.c の fault_bits は app_init で消えない（実機ではリセットで 0）ので、前の試験の FAULT が残っていたら
 * FAULT → CLEAR_FAULT で消して、FAULT レジスタ 0 の DISABLED から始める */
static void setup_clean(void)
{
    setup();
    if (rd8(R_FAULT) != 0) {
        CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
        g_vm_mv = 0;
        tick10(10);
        CHECK(rd8(R_STATE) == APP_FAULT);
        g_vm_mv = 24000;
        tick10(6);
        CHECK(wr8(0x50, CMD_CLEAR_FAULT) == RESULT_OK);
        CHECK(rd8(R_FAULT) == 0);
        CHECK(rd8(R_STATE) == APP_DISABLED);
    }
}

static void to_enabled_clean(void)
{
    setup_clean();
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    CHECK(rd8(R_STATE) == APP_ENABLED);
}

/* DISABLED から VM を落として NO_VM にする（vm_ok = false、スタンバイ） */
static void to_no_vm(void)
{
    setup_clean();
    g_vm_mv = 0;
    tick10(3);
    CHECK(rd8(R_STATE) == APP_NO_VM);
    CHECK(!g_awake);
}

/* FR-MON-02・03: 異常（NO_VM）からの復帰はヒステリシスの内側（VM_UV_SLOW_MV + 0.5 V〜27.5 V）、かつ 50 ms 安定してから */
static void test_vm_recovery_hysteresis(void)
{
    /* 正常範囲（8.5〜28.0 V）の内側でもヒステリシス帯（8.5〜9.0、27.5〜28.0 V）では復帰しない */
    static const uint32_t no[] = {0, 8499, 8600, 8999, 27501, 27900, 28001, 32000};
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) {
        to_no_vm();
        g_vm_mv = no[i];
        tick10(20);
        CHECK(rd8(R_STATE) == APP_NO_VM);
        CHECK(!g_awake);
    }
    static const uint32_t yes[] = {9000, 9001, 12000, 24000, 27499, 27500};
    for (unsigned i = 0; i < sizeof yes / sizeof yes[0]; i++) {
        to_no_vm();
        g_vm_mv = yes[i];
        tick10(5);
        CHECK(rd8(R_STATE) == APP_DISABLED);
        CHECK(g_awake);
    }
    /* しきい値の設定に追従する：VM_UV_SLOW_MV=12000 なら 12500 未満では復帰しない */
    to_no_vm();
    CHECK(wr16(0x62, 12000) == RESULT_OK);
    g_vm_mv = 12499;
    tick10(20);
    CHECK(rd8(R_STATE) == APP_NO_VM);
    g_vm_mv = 12500;
    tick10(5);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    /* DISABLED 中は VM_UV_SLOW_MV 未満が 2 回続くと NO_VM（1 回だけでは戻らない） */
    g_vm_mv = 11999;
    tick10(1);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    g_vm_mv = 24000;
    tick10(1);
    g_vm_mv = 11999;
    tick10(2);
    CHECK(rd8(R_STATE) == APP_NO_VM);
}

/* FR-MON-03: 正常が 50 ms 続くまでスタンバイを解除しない。途中で乱れたら数え直す */
static void test_vm_stable_50ms_before_wake(void)
{
    to_no_vm();
    g_vm_mv = 24000;
    tick10(4);                                /* 40 ms */
    CHECK(rd8(R_STATE) == APP_NO_VM);
    CHECK(!g_awake);
    tick10(1);                                /* 50 ms */
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK(g_awake);

    to_no_vm();
    g_vm_mv = 24000;
    tick10(4);
    g_vm_mv = 0;
    tick10(1);                                /* 乱れ */
    g_vm_mv = 24000;
    tick10(4);                                /* 乱れの後 40 ms */
    CHECK(rd8(R_STATE) == APP_NO_VM);
    CHECK(!g_awake);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_DISABLED);
}

/* FR-MON-02・04: ENABLED 中は VM_UV_SLOW_MV（8.5 V）以上〜28.0 V なら長く続けても FAULT にならない */
static void test_vm_enabled_in_range(void)
{
    static const uint32_t ok[] = {8500, 8501, 11000, 24000, 27900, 27999, 28000};
    for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        to_enabled_clean();
        g_vm_mv = ok[i];
        tick10(300);
        CHECK(rd8(R_STATE) == APP_ENABLED);
        CHECK(rd8(R_FAULT) == 0);
    }
}

/* FR-MON-04（低電圧・一発）: VM_UV_FAST_MV（6000 mV）未満が VM_UV_FAST_MS（100 ms）続いたら FAULT（bit3）。
 * 10 ms 周期で積算: 9 回（90 ms）は FAULT にならず、10 回（100 ms）目で FAULT。ちょうど 6000 は対象外 */
static void test_vm_uv_fast_duration(void)
{
    static const uint32_t bad[] = {5999, 5000, 1, 0};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        to_enabled_clean();
        calls_clear();
        dlog_clear();
        g_vm_mv = bad[i];
        tick10(9);                            /* 90 ms */
        CHECK(rd8(R_STATE) == APP_ENABLED);
        CHECK(rd8(R_FAULT) == 0);
        tick10(1);                            /* 100 ms */
        CHECK(rd8(R_STATE) == APP_FAULT);
        CHECK(rd8(R_FAULT) == 0x08);
        CHECK(strchr(g_calls, 'E') != NULL);  /* パルス停止 */
        CHECK(strchr(g_dlog, 'D') != NULL);   /* EN=Low */
        CHECK(strchr(g_dlog, 'Z') != NULL);   /* スタンバイ */
    }
    /* 長く正常だった後の谷でも、100 ms 続けば FAULT */
    to_enabled_clean();
    tick10(50);
    g_vm_mv = 5999;
    tick10(9);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* 1 サンプルの谷は FAULT にならない */
    to_enabled_clean();
    g_vm_mv = 0;
    tick10(1);
    g_vm_mv = 24000;
    tick10(50);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);

    /* 途中で 6000 以上に戻ると積算を 0 に戻す：90 ms → 1 サンプル復帰（ちょうど 6000 でも戻る）→ 再び 90 ms では FAULT にならない */
    to_enabled_clean();
    g_vm_mv = 5999;
    tick10(9);
    g_vm_mv = 6000;
    tick10(1);
    g_vm_mv = 5999;
    tick10(9);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* 谷を交互に繰り返しても（途中で復帰するので）FAULT にならない */
    to_enabled_clean();
    for (int k = 0; k < 40; k++) {
        g_vm_mv = 5999;
        tick10(9);
        g_vm_mv = 24000;
        tick10(1);
    }
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);

    /* 再 ENABLE で積算は 0 から：DISABLE → ENABLE をまたいで持ち越さない */
    to_enabled_clean();
    g_vm_mv = 5999;
    tick10(8);
    CHECK(wr8(0x50, CMD_DISABLE) == RESULT_OK);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    tick10(9);
    CHECK(rd8(R_STATE) == APP_ENABLED);

    /* ちょうど 6000 は一発判定の対象外（継続判定の 8.5 V 未満には該当するので、1 s 未満なら FAULT にならない） */
    to_enabled_clean();
    g_vm_mv = 6000;
    tick10(99);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);
}

/* FR-MON-04（低電圧・継続）: VM_UV_SLOW_MV（8500 mV）未満が VM_UV_SLOW_MS（1000 ms）続いたら FAULT（bit3）。
 * 10 ms 周期で積算: 99 回（990 ms）は FAULT にならず、100 回（1000 ms）目で FAULT。ちょうど 8500 は対象外 */
static void test_vm_uv_slow_duration(void)
{
    to_enabled_clean();
    g_vm_mv = 8499;
    tick10(99);                               /* 990 ms */
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);
    tick10(1);                                /* 1000 ms */
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* 6000 以上 8500 未満の全域で同じ */
    static const uint32_t mid[] = {6000, 7000, 8000};
    for (unsigned i = 0; i < sizeof mid / sizeof mid[0]; i++) {
        to_enabled_clean();
        g_vm_mv = mid[i];
        tick10(99);
        CHECK(rd8(R_STATE) == APP_ENABLED);
        tick10(1);
        CHECK(rd8(R_STATE) == APP_FAULT);
        CHECK(rd8(R_FAULT) == 0x08);
    }

    /* ちょうど 8500 は対象外（積算されない） */
    to_enabled_clean();
    g_vm_mv = 8500;
    tick10(300);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);

    /* 途中で 8500 以上に戻ると積算を 0 に戻す：990 ms → 1 サンプル復帰 → 再び 990 ms では FAULT にならない */
    to_enabled_clean();
    g_vm_mv = 8499;
    tick10(99);
    g_vm_mv = 8500;
    tick10(1);
    g_vm_mv = 8499;
    tick10(99);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* 谷を交互に繰り返しても（途中で復帰するので）FAULT にならない */
    to_enabled_clean();
    for (int k = 0; k < 40; k++) {
        g_vm_mv = 8499;
        tick10(50);
        g_vm_mv = 24000;
        tick10(1);
    }
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);

    /* 再 ENABLE で積算は 0 から：DISABLE → ENABLE をまたいで持ち越さない */
    to_enabled_clean();
    g_vm_mv = 8499;
    tick10(90);
    CHECK(wr8(0x50, CMD_DISABLE) == RESULT_OK);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    tick10(98);
    CHECK(rd8(R_STATE) == APP_ENABLED);
}

/* FAULT 解除後の積算は 0 から。VM が低いまま解除すると NO_VM、復帰すれば DISABLED（FR-MON-05 のとおり） */
static void test_vm_uv_after_clear_fault(void)
{
    to_enabled_clean();
    g_vm_mv = 5999;
    tick10(10);
    CHECK(rd8(R_STATE) == APP_FAULT);
    tick10(3);                                /* vm_ok が false になる */
    CHECK(wr8(0x50, CMD_CLEAR_FAULT) == RESULT_OK);
    CHECK(rd8(R_FAULT) == 0);
    CHECK(rd8(R_STATE) == APP_NO_VM);         /* 低電圧が続くので NO_VM */
    g_vm_mv = 24000;
    tick10(6);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    g_vm_mv = 8499;
    tick10(99);
    CHECK(rd8(R_STATE) == APP_ENABLED);       /* 前回の積算は残っていない */
}

/* 低電圧しきい値の設定が判定に反映される（CAN の書き込みで変更） */
static void test_vm_uv_thresholds_configurable(void)
{
    /* fast = 7000：6999 が 100 ms で FAULT、7000 では FAULT にならない（slow 8500 なので積算は進む） */
    to_enabled_clean();
    CHECK(wr16(0x60, 7000) == RESULT_OK);
    g_vm_mv = 7000;
    tick10(10);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    g_vm_mv = 6999;
    tick10(9);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* fast_ms = 300：5999 が 290 ms は大丈夫、300 ms で FAULT（slow は 1000 ms のまま） */
    to_enabled_clean();
    CHECK(wr16(0x66, 300) == RESULT_OK);
    g_vm_mv = 5999;
    tick10(29);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* fast_ms = 10（最小）：1 サンプルで FAULT */
    to_enabled_clean();
    CHECK(wr16(0x66, 10) == RESULT_OK);
    g_vm_mv = 5999;
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);

    /* fast_ms = 60000（最大）：59990 ms は大丈夫（5999 回）、60000 ms で FAULT。
     * slow_ms も 60000 にしておく（既定の 1000 ms では継続判定が先に効くため） */
    to_enabled_clean();
    CHECK(wr16(0x64, 60000) == RESULT_OK);
    CHECK(wr16(0x66, 60000) == RESULT_OK);
    g_vm_mv = 5999;
    tick10(5999);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* fast_ms と slow_ms の併用（既定）：5999 mV は 100 ms、8499 mV は 1000 ms で FAULT */
    to_enabled_clean();
    g_vm_mv = 8499;
    tick10(99);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    to_enabled_clean();
    g_vm_mv = 5999;
    tick10(10);
    CHECK(rd8(R_STATE) == APP_FAULT);
    /* 8499 → 5999 に下がると fast は 5999 になってからの 100 ms。slow の積算（8499 から）は続いている */
    to_enabled_clean();
    g_vm_mv = 8499;
    tick10(50);
    g_vm_mv = 5999;
    tick10(9);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    /* fast_ms が slow_ms より長くてもよい（大小関係の制約なし）：slow_ms = 100、fast_ms = 500 */
    to_enabled_clean();
    CHECK(wr16(0x64, 100) == RESULT_OK);
    CHECK(wr16(0x66, 500) == RESULT_OK);
    g_vm_mv = 5999;
    tick10(9);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);                                /* slow の 100 ms が先に満了 */
    CHECK(rd8(R_STATE) == APP_FAULT);

    /* slow_mv = 12000、slow_ms = 100：11999 が 90 ms は大丈夫、100 ms で FAULT */
    to_enabled_clean();
    CHECK(wr16(0x62, 12000) == RESULT_OK);
    CHECK(wr16(0x64, 100) == RESULT_OK);
    g_vm_mv = 11999;
    tick10(9);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x08);

    /* slow_ms = 10（最小）：1 サンプルで FAULT */
    to_enabled_clean();
    CHECK(wr16(0x64, 10) == RESULT_OK);
    g_vm_mv = 8499;
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);

    /* slow_ms = 60000（最大）：59990 ms は大丈夫（5999 回）、60000 ms で FAULT */
    to_enabled_clean();
    CHECK(wr16(0x64, 60000) == RESULT_OK);
    g_vm_mv = 8499;
    tick10(5999);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
}

/* 低電圧しきい値の書き込み：範囲内で fast < slow を保つ順に書ける。不正値は INVALID で値は変わらない（CAN 経由と同じ app_reg_write） */
static void test_vm_uv_register_write_rules(void)
{
    setup();
    CHECK(wr16(0x60, 5000) == RESULT_OK);
    CHECK(rd16(0x60) == 5000);
    CHECK((rd8(R_CFG_STATUS) & 0x02) != 0);   /* 未保存の変更あり */
    /* fast >= slow は拒否 */
    CHECK(wr16(0x60, 8500) == RESULT_INVALID);
    CHECK(rd16(0x60) == 5000);
    CHECK(wr16(0x62, 5000) == RESULT_INVALID);
    CHECK(rd16(0x62) == 8500);
    CHECK(wr16(0x62, 4000) == RESULT_INVALID);
    CHECK(rd16(0x62) == 8500);
    /* 範囲外 */
    CHECK(wr16(0x60, 999) == RESULT_INVALID);
    CHECK(wr16(0x62, 27001) == RESULT_INVALID);
    CHECK(wr16(0x64, 9) == RESULT_INVALID);
    CHECK(wr16(0x64, 60001) == RESULT_INVALID);
    CHECK(wr16(0x66, 9) == RESULT_INVALID);
    CHECK(wr16(0x66, 0) == RESULT_INVALID);
    CHECK(wr16(0x66, 60001) == RESULT_INVALID);
    CHECK(rd16(0x60) == 5000 && rd16(0x62) == 8500 && rd16(0x64) == 1000 && rd16(0x66) == 100);
    CHECK(wr16(0x66, 10) == RESULT_OK);
    CHECK(wr16(0x66, 60000) == RESULT_OK);
    CHECK(rd16(0x66) == 60000);
    CHECK(wr16(0x66, 100) == RESULT_OK);
    /* fast_ms と slow_ms の大小は問わない */
    CHECK(wr16(0x64, 10) == RESULT_OK);
    CHECK(wr16(0x66, 5000) == RESULT_OK);
    CHECK(wr16(0x64, 1000) == RESULT_OK);
    CHECK(wr16(0x66, 100) == RESULT_OK);
    /* 上げる側は slow を先に、下げる側は fast を先に */
    CHECK(wr16(0x62, 20000) == RESULT_OK);
    CHECK(wr16(0x60, 15000) == RESULT_OK);
    CHECK(rd16(0x60) == 15000 && rd16(0x62) == 20000);
    /* 1 フレームで 4 つ（0x60〜0x67 は 8 バイト）：現在値を基準に 1 つずつ検証するので、順序が合えば全部反映 */
    const uint8_t d[] = {0x70, 0x17, 0x34, 0x21, 0xE8, 0x03, 0x64, 0x00};   /* fast 6000 → 先に検証される。slow 8500、ms 1000、fast_ms 100 */
    CHECK(wr(0x60, d, 8) == RESULT_OK);
    CHECK(rd16(0x60) == 6000 && rd16(0x62) == 8500 && rd16(0x64) == 1000 && rd16(0x66) == 100);
    /* 1 バイトだけの書き込み（部分書き込み）は拒否 */
    CHECK(wr8(0x60, 0x10) == RESULT_INVALID);
    CHECK(wr8(0x65, 0x10) == RESULT_INVALID);
    CHECK(wr8(0x66, 0x10) == RESULT_INVALID);
    CHECK(wr8(0x67, 0x10) == RESULT_INVALID);
    CHECK(rd16(0x60) == 6000 && rd16(0x64) == 1000 && rd16(0x66) == 100);
    /* 工場出荷値に戻る */
    CHECK(wr16(0x62, 20000) == RESULT_OK);
    CHECK(wr16(0x66, 777) == RESULT_OK);
    CHECK(wr8(0x50, CMD_FACTORY_SETTINGS) == RESULT_OK);
    CHECK(rd16(0x60) == 6000 && rd16(0x62) == 8500 && rd16(0x64) == 1000 && rd16(0x66) == 100);
}

/* 保存設定の読み込み：版 4 のレコードのしきい値が読める。版 3 のレコードは既定値で補う。LOAD でも反映 */
static void test_vm_uv_saved_and_old_records(void)
{
    settings_t t;
    settings_defaults(&t);
    t.vm_uv_fast_mv = 4321;
    t.vm_uv_slow_mv = 9876;
    t.vm_uv_slow_ms = 2345;
    t.vm_uv_fast_ms = 250;
    t.run_current_ma = 1700;
    nv_clear();
    nv_put_v4(&t);
    boot();
    CHECK((rd8(R_CFG_STATUS) & 0x01) != 0);
    CHECK(rd16(0x20) == 1700);
    CHECK(rd16(0x60) == 4321 && rd16(0x62) == 9876 && rd16(0x64) == 2345 && rd16(0x66) == 250);
    CHECK((rd8(R_CFG_STATUS) & 0x08) == 0);   /* 補正なし */
    /* 読み込んだしきい値が判定に効く：9876 + 500 未満では起動しない側を NO_VM → 復帰で確認 */
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    g_vm_mv = 4322;                           /* fast 4321 以上、slow 9876 未満 */
    tick10(234);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);                                /* 2350 ms */
    CHECK(rd8(R_STATE) == APP_FAULT);
    /* LOAD で書き換えた値が保存値に戻る */
    CHECK(wr16(0x60, 1000) == RESULT_OK);
    g_vm_mv = 24000;
    tick10(6);
    CHECK(wr8(0x50, CMD_CLEAR_FAULT) == RESULT_OK);
    CHECK(wr8(0x50, CMD_LOAD_SETTINGS) == RESULT_OK);
    CHECK(rd16(0x60) == 4321);

    /* 版 3（40 バイト）の保存設定：しきい値は既定値 */
    settings_defaults(&t);
    t.run_current_ma = 1700;
    nv_clear();
    nv_put(&t);
    boot();
    CHECK((rd8(R_CFG_STATUS) & 0x01) != 0);
    CHECK(rd16(0x20) == 1700);
    CHECK(rd16(0x60) == 6000 && rd16(0x62) == 8500 && rd16(0x64) == 1000 && rd16(0x66) == 100);

    /* fast_ms 追加前に保存された版 4（この領域が予約の 0）：既定値 100 で補い、補正（CORRECTED）にはしない */
    settings_defaults(&t);
    t.vm_uv_fast_ms = 0;
    t.run_current_ma = 1700;
    nv_clear();
    nv_put_v4(&t);
    boot();
    CHECK((rd8(R_CFG_STATUS) & 0x01) != 0);
    CHECK(rd16(0x20) == 1700);
    CHECK(rd16(0x66) == 100);
    CHECK((rd8(R_CFG_STATUS) & 0x08) == 0);

    /* 版 4 でも範囲外・fast >= slow の保存値は補正される（CORRECTED） */
    settings_defaults(&t);
    t.vm_uv_fast_mv = 9000;
    t.vm_uv_slow_mv = 8000;
    nv_clear();
    nv_put_v4(&t);
    boot();
    CHECK(rd16(0x60) == 6000 && rd16(0x62) == 8500);
}

/* FR-MON-04（過電圧）: ENABLED 中に 28.0 V 超が 10 ms 周期で 2 回連続したとき FAULT（bit4）。1 回だけでは遷移しない。ちょうど 28000 は対象外 */
static void test_vm_enabled_fault_overvoltage(void)
{
    static const uint32_t bad[] = {28001, 32000};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        to_enabled_clean();
        calls_clear();
        dlog_clear();
        g_vm_mv = bad[i];
        tick10(1);
        CHECK(rd8(R_STATE) == APP_ENABLED);   /* 1 回だけでは遷移しない */
        CHECK(rd8(R_FAULT) == 0);
        tick10(1);
        CHECK(rd8(R_STATE) == APP_FAULT);
        CHECK(rd8(R_FAULT) == 0x10);
        CHECK(strchr(g_calls, 'E') != NULL);  /* パルス停止 */
        CHECK(strchr(g_dlog, 'D') != NULL);   /* EN=Low */
        CHECK(strchr(g_dlog, 'Z') != NULL);   /* スタンバイ */
    }
    /* 1 回だけ範囲外で、次が正常なら数え直す（交互に繰り返しても FAULT にならない） */
    to_enabled_clean();
    for (int k = 0; k < 10; k++) {
        g_vm_mv = 28001;
        tick10(1);
        g_vm_mv = 24000;
        tick10(1);
    }
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);
    /* 低電圧の継続中に過電圧になっても、過電圧は 2 回連続で検出する（vm_ok の状態によらない） */
    to_enabled_clean();
    g_vm_mv = 8000;
    tick10(5);                                /* 電源 OK は失われるが、まだ FAULT ではない */
    CHECK(rd8(R_STATE) == APP_ENABLED);
    g_vm_mv = 30000;
    tick10(1);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x10);
}

/* FR-MON-06・07: 基板温度 70 °C 以上で警告（STATUS bit5）、80 °C 以上で過熱異常（FAULT bit5）。ENABLED 中。
 * 無効値（断線・短絡）は保護判定しない。MCU 温度は 0x14 に公開 */
static void test_board_temp_warn_and_fault(void)
{
    to_enabled_clean();
    g_board_temp = 699;
    tick10(3);
    CHECK((rd8(R_STATUS) & 0x20) == 0);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd16(0x12) == 699);                 /* BOARD_TEMP */
    CHECK(rd16(0x14) == 300);                 /* MCU_TEMP（FR-MON-07） */

    g_board_temp = 700;
    tick10(3);
    CHECK((rd8(R_STATUS) & 0x20) != 0);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);

    g_board_temp = 799;
    tick10(3);
    CHECK((rd8(R_STATUS) & 0x20) != 0);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);

    g_board_temp = 800;
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x20);
    CHECK((rd8(R_STATUS) & 0x20) != 0);

    to_enabled_clean();
    g_board_temp = 1000;
    tick10(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(rd8(R_FAULT) == 0x20);

    to_enabled_clean();
    g_board_temp = TEMP_INVALID;
    tick10(5);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_FAULT) == 0);
    CHECK((rd8(R_STATUS) & 0x20) == 0);
}

/* FR-MON-09: 通信タイムアウト（COMM_TIMEOUT [ms]）を超えて CAN 要求がないと、MOVE_ABS 動作中でも減速停止する。0 = 無効 */
static void test_comm_timeout_stops_move_abs(void)
{
    to_enabled_clean();
    CHECK(wr16(0x26, 100) == RESULT_OK);
    g_last_req = g_now;
    CHECK(wr32(0x40, 100000) == RESULT_OK);
    g_running = true;                         /* パルス出力中 */
    calls_clear();
    tick1(100);                               /* 最後の要求から 100 ms（超えていない） */
    CHECK(strchr(g_calls, 'S') == NULL);
    tick1(1);                                 /* 101 ms */
    CHECK(strchr(g_calls, 'S') != NULL);      /* 減速停止 */
    CHECK(strchr(g_calls, 'E') == NULL);      /* 急停止ではない */

    /* 要求が届き続ければ止まらない */
    to_enabled_clean();
    CHECK(wr16(0x26, 100) == RESULT_OK);
    g_last_req = g_now;
    CHECK(wr32(0x40, 100000) == RESULT_OK);
    g_running = true;
    calls_clear();
    for (int k = 0; k < 10; k++) {
        tick1(50);
        g_last_req = g_now;
    }
    CHECK(strchr(g_calls, 'S') == NULL);

    /* 0 = 無効: 要求が長く途絶えても止まらない */
    to_enabled_clean();
    CHECK(rd16(0x26) == 0);
    g_last_req = 0;
    CHECK(wr32(0x40, 100000) == RESULT_OK);
    g_running = true;
    calls_clear();
    tick1(700);
    CHECK(strchr(g_calls, 'S') == NULL);
}

/* FR-COM-10: ENABLED → FAULT でちょうど 1 回通知（[STATE][FAULT]）。FAULT 継続中は再度通知しない */
static void test_fault_notify_once(void)
{
    to_enabled_clean();
    tick1(2);
    CHECK(g_notify_calls == 0u);
    g_vm_mv = 0;
    tick10(10);
    CHECK(rd8(R_STATE) == APP_FAULT);
    tick1(1);
    CHECK(g_notify_calls == 1u);
    CHECK(g_notify_state == APP_FAULT);
    CHECK(g_notify_fault == 0x08);
    tick1(100);
    tick10(10);
    tick1(100);
    CHECK(g_notify_calls == 1u);              /* FAULT 継続中は呼ばれない */

    /* 解除して再び ENABLED → FAULT になれば、もう 1 回通知する */
    g_vm_mv = 24000;
    tick10(6);
    CHECK(wr8(0x50, CMD_CLEAR_FAULT) == RESULT_OK);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    tick1(2);
    CHECK(g_notify_calls == 1u);
    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);
    tick1(2);
    CHECK(g_notify_calls == 1u);
    app_on_driver_fault_isr(DRV_FAULT_ISD);   /* LO による異常 */
    tick1(1);
    CHECK(rd8(R_STATE) == APP_FAULT);
    CHECK(g_notify_calls == 2u);
    CHECK(g_notify_state == APP_FAULT);
    CHECK(g_notify_fault == 0x02);
    tick1(50);
    CHECK(g_notify_calls == 2u);
}

/* レジスタ 0x3E STEPS_PER_REV: 1〜65535。0 は CMD_RESULT=2 で反映しない */
static void test_steps_per_rev_range(void)
{
    setup_clean();
    CHECK(wr16(0x3E, 0) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    CHECK(rd16(0x3E) == 200);
    CHECK(wr16(0x3E, 1) == RESULT_OK);
    CHECK(rd16(0x3E) == 1);
    CHECK(wr16(0x3E, 0) == RESULT_INVALID);
    CHECK(rd16(0x3E) == 1);                   /* 直前の値のまま */
    CHECK(wr16(0x3E, 65535) == RESULT_OK);
    CHECK(rd16(0x3E) == 65535);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
}

/* FR-POS-06: SYNC_POSITION は MOVING 中 CMD_RESULT=1、センサ無効 3、N が INT32_MAX 超 2。いずれも実行しない */
static void test_sync_position_rejections(void)
{
    /* MOVING 中（センサが有効でも）は拒否 */
    setup_clean();
    g_pos_valid = true;
    g_raw = 1024;
    g_running = true;
    calls_clear();
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_REJECTED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
    CHECK(strchr(g_calls, 'P') == NULL);
    CHECK((rd8(0x19) & 0x10) == 0);
    g_running = false;

    /* センサ無効は CMD_RESULT=3 */
    setup_clean();
    g_pos_valid = false;
    calls_clear();
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_FAILED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_FAILED);
    CHECK(strchr(g_calls, 'P') == NULL);
    CHECK((rd8(0x19) & 0x10) == 0);
    CHECK(rd32(0x08) == 0);

    /* N が INT32_MAX 超（position_sync_steps が false）は CMD_RESULT=2 */
    setup_clean();
    g_pos_valid = true;
    g_raw = 1024;
    g_sync_ok = false;
    calls_clear();
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_INVALID);
    CHECK(rd8(R_CMD_RESULT) == RESULT_INVALID);
    CHECK(strchr(g_calls, 'P') == NULL);
    CHECK((rd8(0x19) & 0x10) == 0);
}

/* FR-POS-06: 成功時は POSITION = a × N / 4096（四捨五入、N = GEAR_RATIO × STEPS_PER_REV × MICROSTEP）、SENSOR_STATUS bit4 = 1。
 * 換算の細部は test_position.c。ここでは設定値（ギヤ比・STEPS_PER_REV・分割・オフセット）が渡ることと反映先を確認する */
static void test_sync_position_success(void)
{
    setup_clean();
    g_pos_valid = true;
    g_raw = 1024;
    g_sync_calc = true;
    CHECK((rd8(0x19) & 0x10) == 0);
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_OK);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
    CHECK(g_sync_a == 1024 && g_sync_gear == 20 && g_sync_spr == 200 && g_sync_ms == 16);   /* 既定の設定 */
    CHECK((int32_t)rd32(0x08) == 16000);      /* 1024 × 64000 / 4096 */
    CHECK((rd8(0x19) & 0x10) != 0);

    /* 設定を変えて同期し直す: ギヤ比 40、STEPS_PER_REV 400、分割 8、オフセット 100。N = 128000 */
    CHECK(wr16(0x54, 40) == RESULT_OK);
    CHECK(wr16(0x3E, 400) == RESULT_OK);
    CHECK(wr8(0x24, 8) == RESULT_OK);
    CHECK(wr16(0x56, 100) == RESULT_OK);
    g_raw = 2048;
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_OK);
    CHECK(g_sync_gear == 40 && g_sync_spr == 400 && g_sync_ms == 8);
    CHECK(g_axis_off == 100);
    CHECK(g_sync_a == 2048);
    CHECK((int32_t)rd32(0x08) == 64000);      /* 2048 × 128000 / 4096 */
    CHECK((rd8(0x19) & 0x10) != 0);

    /* 負の a（原点から負方向）は負の POSITION になる。スタブの position_axis_count は raw を int16 として返す */
    g_raw = (uint16_t)-1024;
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_OK);
    CHECK(g_sync_a == -1024);
    CHECK((int32_t)rd32(0x08) == -32000);     /* −1024 × 128000 / 4096 */
    g_raw = (uint16_t)-2048;
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_OK);
    CHECK(g_sync_a == -2048);
    CHECK((int32_t)rd32(0x08) == -64000);
    g_raw = 2047;
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_OK);
    CHECK(g_sync_a == 2047);
    CHECK((int32_t)rd32(0x08) == 63969);      /* 63968.75 → 63969 */

    /* ENABLED で停止中でも受け付ける */
    to_enabled_clean();
    g_pos_valid = true;
    g_raw = 0;
    g_sync_calc = true;
    g_pos = 777;
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_OK);
    CHECK((int32_t)rd32(0x08) == 0);
}

/* SENSOR_STATUS（0x19）・SENSOR_RAW（0x1A）・SHAFT_ANGLE（0x1C）は position の値を反映。無効時は RAW が 0xFFFF、角度は 0x8000（符号付き） */
static void test_sensor_registers(void)
{
    setup_clean();
    CHECK(rd16(0x1A) == 0xFFFF);
    CHECK(rd16(0x1C) == 0x8000);
    CHECK(rd8(0x19) == 0);

    g_pstatus = 0x01;                         /* 有効 */
    g_raw = 1234;
    g_shaft = 4500;
    CHECK(rd8(0x19) == 0x01);
    CHECK(rd16(0x1A) == 1234);
    CHECK(rd16(0x1C) == 4500);
    uint8_t b[5];
    app_reg_read(0x19, 5, b);                 /* まとめて読んでも同じ */
    CHECK(b[0] == 0x01 && (b[1] | (b[2] << 8)) == 1234 && (b[3] | (b[4] << 8)) == 4500);

    g_pstatus = 0x01 | 0x02;                  /* 磁石が強すぎ（MH）も反映 */
    CHECK(rd8(0x19) == 0x03);

    g_pos_valid = true;                       /* SYNC_POSITION 後は bit4 が加わる */
    CHECK(wr8(0x50, CMD_SYNC_POSITION) == RESULT_OK);
    CHECK(rd8(0x19) == 0x13);

    g_pstatus = 0;                            /* 無効に戻る */
    g_raw = 0xFFFF;
    g_shaft = (int16_t)0x8000;
    CHECK(rd16(0x1A) == 0xFFFF);
    CHECK(rd16(0x1C) == 0x8000);

    /* 負の角度は 2 の補数で読める（−0.01° は 0xFFFF、−180° は 0xB9B0。0xFFFF は無効値ではない） */
    g_pstatus = 0x01;
    g_raw = 100;
    g_shaft = -1;
    CHECK(rd16(0x1C) == 0xFFFF);
    g_shaft = -18000;
    CHECK(rd16(0x1C) == 0xB9B0);
    g_shaft = 17999;
    CHECK(rd16(0x1C) == 17999);
}

/* FR-DRV-06: 停止後 HOLD_DELAY 経過で保持電流へ切り替え、動作開始時は運転電流へ戻してから最初のパルスを出す
 * （運転電流へ戻した後 CURRENT_SETTLE_MS 待つ） */
static void test_hold_current_switching(void)
{
    to_enabled_clean();
    CHECK(wr16(0x3C, 100) == RESULT_OK);      /* HOLD_DELAY = 100 ms */
    CHECK(g_cur_last == 1000);                /* 有効にした直後は運転電流 */
    CHECK((rd8(R_STATUS) & 0x40) == 0);
    tick1(99);
    CHECK(g_cur_last == 1000);
    CHECK((rd8(R_STATUS) & 0x40) == 0);
    tick1(1);
    CHECK(g_cur_last == 500);                 /* 保持電流 */
    CHECK((rd8(R_STATUS) & 0x40) != 0);       /* STATUS bit6 */

    /* 動作開始: 運転電流へ戻してから、CURRENT_SETTLE_MS 経ってから最初のパルス */
    g_sim = true;
    CHECK(wr32(0x48, 500) == RESULT_OK);
    tick1(1);
    CHECK(g_cur_last == 1000);
    CHECK((rd8(R_STATUS) & 0x40) == 0);
    CHECK(!g_running);
    tick1(CURRENT_SETTLE_MS - 1u);
    CHECK(!g_running);                        /* まだ待ち */
    tick1(1);
    CHECK(g_running);

    /* 動作中は保持電流にならない。停止後 HOLD_DELAY で保持電流 */
    tick1(300);
    CHECK(g_cur_last == 1000);
    g_running = false;
    tick1(99);
    CHECK(g_cur_last == 1000);
    tick1(1);
    CHECK(g_cur_last == 500);
}

/* FR-DRV-08: 電気角初期化コマンドは停止中のみ（RESET パルスを出す）。動作中・原点復帰中は拒否 */
static void test_reset_elec_angle_command(void)
{
    setup_clean();
    CHECK(wr8(0x50, CMD_RESET_ELEC_ANGLE) == RESULT_OK);
    CHECK(g_reset_calls == 1u);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);

    CHECK(wr8(0x50, CMD_ENABLE) == RESULT_OK);   /* ENABLED で停止中も可 */
    CHECK(wr8(0x50, CMD_RESET_ELEC_ANGLE) == RESULT_OK);
    CHECK(g_reset_calls == 2u);

    g_running = true;                            /* 動作中は拒否 */
    CHECK(wr8(0x50, CMD_RESET_ELEC_ANGLE) == RESULT_REJECTED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_REJECTED);
    CHECK(g_reset_calls == 2u);
    g_running = false;

    to_home_ready(true);                         /* 原点復帰中は拒否 */
    CHECK(wr8(0x50, CMD_HOME_POS) == RESULT_OK);
    tick1(3);
    CHECK((rd8(R_INPUT) & 0x04) != 0);
    CHECK(wr8(0x50, CMD_RESET_ELEC_ANGLE) == RESULT_REJECTED);
    CHECK(g_reset_calls == 0u);
}

/* FR-UI-06: SWITCH1 + SWITCH2 同時 2 秒長押しで DISABLED ⇔ ENABLED。2 秒未満では切り替えない */
static void test_chord_toggles_enable(void)
{
    setup_clean();
    tick1(2);
    g_sw1 = g_sw2 = true;
    tick1(1990);                              /* 2 秒未満 */
    CHECK(rd8(R_STATE) == APP_DISABLED);
    g_sw1 = g_sw2 = false;
    tick1(2);
    CHECK(rd8(R_STATE) == APP_DISABLED);

    calls_clear();
    g_sw1 = g_sw2 = true;
    tick1(1990);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    tick1(20);                                /* 2 秒超 */
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(rd8(R_CMD_RESULT) == RESULT_OK);
    CHECK(strchr(g_calls, 'R') == NULL);      /* 同時押しではジョグしない */
    tick1(2100);                              /* 押し続けても繰り返さない */
    CHECK(rd8(R_STATE) == APP_ENABLED);
    g_sw1 = g_sw2 = false;
    tick1(2);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    CHECK(strchr(g_calls, 'R') == NULL);

    /* ENABLED → DISABLED */
    g_sw1 = g_sw2 = true;
    tick1(1990);
    CHECK(rd8(R_STATE) == APP_ENABLED);
    tick1(20);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    g_sw1 = g_sw2 = false;
    tick1(2);
    CHECK(rd8(R_STATE) == APP_DISABLED);
}

/* FR-UI-06: FAULT 中は同時 2 秒長押しで異常解除 */
static void test_chord_clears_fault(void)
{
    to_enabled_clean();
    g_vm_mv = 0;
    tick10(10);
    CHECK(rd8(R_STATE) == APP_FAULT);
    g_vm_mv = 24000;
    tick10(6);                                /* 原因を取り除く */
    CHECK(rd8(R_STATE) == APP_FAULT);
    tick1(2);
    g_sw1 = g_sw2 = true;
    tick1(1990);
    CHECK(rd8(R_STATE) == APP_FAULT);         /* 2 秒未満 */
    CHECK(rd8(R_FAULT) == 0x08);
    tick1(20);
    CHECK(rd8(R_STATE) == APP_DISABLED);
    CHECK(rd8(R_FAULT) == 0);
    g_sw1 = g_sw2 = false;
    tick1(2);
    CHECK(rd8(R_STATE) == APP_DISABLED);
}

/* FR-UI-05: SWITCH1/SWITCH2 を単独で押している間、ジョグ速度で回転（FLAGS bit1 有効時）。離すと減速停止 */
static void test_switch_jog(void)
{
    to_enabled_clean();                             /* 既定の FLAGS = 0x02（ローカルジョグ有効） */
    tick1(2);
    calls_clear();
    g_sw1 = true;
    tick1(3);
    CHECK(strcmp(g_calls, "R") == 0);
    CHECK(g_run == 1600);                     /* JOG_SPEED の既定 */
    CHECK((rd8(R_STATUS) & 0x08) != 0);       /* STATUS bit3 = SWITCH1 */
    g_sw1 = false;
    tick1(2);
    CHECK(strcmp(g_calls, "RS") == 0);
    calls_clear();
    g_sw2 = true;
    tick1(3);
    CHECK(strcmp(g_calls, "R") == 0);
    CHECK(g_run == -1600);
    CHECK((rd8(R_STATUS) & 0x10) != 0);       /* STATUS bit4 = SWITCH2 */
    g_sw2 = false;
    tick1(2);
    CHECK(strcmp(g_calls, "RS") == 0);

    /* ジョグ速度の設定が反映される */
    CHECK(wr32(0x38, 700) == RESULT_OK);
    calls_clear();
    g_sw1 = true;
    tick1(2);
    CHECK(g_run == 700);
    g_sw1 = false;
    tick1(2);

    /* FLAGS bit1 = 0（ジョグ無効）では回転しない */
    CHECK(wr8(0x25, 0x00) == RESULT_OK);
    calls_clear();
    g_sw1 = true;
    tick1(3);
    g_sw1 = false;
    tick1(2);
    g_sw2 = true;
    tick1(3);
    g_sw2 = false;
    tick1(2);
    CHECK(strchr(g_calls, 'R') == NULL);

    /* DISABLED 中も回転しない */
    setup_clean();
    calls_clear();
    g_sw1 = true;
    tick1(3);
    g_sw1 = false;
    tick1(2);
    CHECK(strchr(g_calls, 'R') == NULL);
}

int main(void)
{
    printf("test_app: app.c register tests\n");
    RUN(test_read_fixed_and_defaults);
    RUN(test_read_little_endian_and_span);
    RUN(test_read_out_of_map_and_zero_regs);
    RUN(test_write_ranges);
    RUN(test_run_current_3500);
    RUN(test_write_microstep_and_flags);
    RUN(test_microstep_only_when_stopped);
    RUN(test_partial_32bit_writes);
    RUN(test_partial_move_commands);
    RUN(test_partial_16bit_writes);
    RUN(test_multi_register_write);
    RUN(test_write_read_only_and_unmapped);
    RUN(test_motion_commands_require_enabled);
    RUN(test_command_register);
    RUN(test_broadcast_command);
    RUN(test_read_snapshot);
    RUN(test_config_status_dirty);
    RUN(test_j10_registers);
    RUN(test_j10_mode_only_when_stopped);
    RUN(test_flags_agc_home_bits);
    RUN(test_agc_write_disabled);
    RUN(test_agc_write_no_vm_and_fault);
    RUN(test_agc_write_enabled_rejected);
    RUN(test_agc_factory_while_enabled);
    RUN(test_agc_load_while_enabled);
    RUN(test_agc_before_wake);
    RUN(test_agc_does_not_change_fault_handling);
    RUN(test_j10_applied_at_boot);
    RUN(test_j10_mode_write_switches_pins);
    RUN(test_enc_count_register);
    RUN(test_input_status_bits);
    RUN(test_input_status_glitch);
    RUN(test_limit_stop_directions);
    RUN(test_limit_stop_conditions);
    RUN(test_move_rejected_at_limit);
    RUN(test_move_abs_direction_uses_position);
    RUN(test_jog_at_limit);
    RUN(test_limit_flag_cleared_by_accepted_move);
    RUN(test_home_start_clears_limit_flag);
    RUN(test_home_command_conditions);
    RUN(test_home_speeds);
    RUN(test_home_sequence_pos);
    RUN(test_home_sequence_neg);
    RUN(test_home_start_while_active);
    RUN(test_home_restart_clears_bits);
    RUN(test_home_fail_opposite);
    RUN(test_home_fail_back_over_one_rev);
    RUN(test_home_abort_by_commands);
    RUN(test_home_abort_by_fault);
    RUN(test_home_abort_by_comm_timeout);
    RUN(test_home_rejects_operations);
    RUN(test_home_blocks_auto_sync);
    RUN(test_vm_recovery_hysteresis);
    RUN(test_vm_stable_50ms_before_wake);
    RUN(test_vm_enabled_in_range);
    RUN(test_vm_uv_fast_duration);
    RUN(test_vm_uv_slow_duration);
    RUN(test_vm_uv_after_clear_fault);
    RUN(test_vm_uv_thresholds_configurable);
    RUN(test_vm_uv_register_write_rules);
    RUN(test_vm_uv_saved_and_old_records);
    RUN(test_vm_enabled_fault_overvoltage);
    RUN(test_board_temp_warn_and_fault);
    RUN(test_comm_timeout_stops_move_abs);
    RUN(test_fault_notify_once);
    RUN(test_steps_per_rev_range);
    RUN(test_sync_position_rejections);
    RUN(test_sync_position_success);
    RUN(test_sensor_registers);
    RUN(test_hold_current_switching);
    RUN(test_reset_elec_angle_command);
    RUN(test_chord_toggles_enable);
    RUN(test_chord_clears_fault);
    RUN(test_switch_jog);

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
