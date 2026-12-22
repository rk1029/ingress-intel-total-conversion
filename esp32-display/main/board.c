/*
 * Waveshare ESP32-S3-Touch-LCD-7 板級初始化（取自 rk1029/diguaqiu-esp32-all firmware/main/board.c）。
 * 腳位、RGB 時序、CH422G 用法已對照官方範例：
 *   https://github.com/waveshareteam/ESP32-S3-Touch-LCD-7
 *   （ESP-IDF/09_lvgl_v9_demo、Arduino/10_lvgl_v9_demo、ESP-IDF/06_TWAItransmit）
 * 板子規格：https://docs.waveshare.net/ESP32-S3-Touch-LCD-7/
 */
#include "board.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "perf.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "board";

static esp_lcd_panel_handle_t s_panel;
static esp_timer_handle_t s_resync_timer;

/* 定期重新同步的間隔。重新同步發生在 VSYNC 空白期，畫面同步時不會看到變化。 */
#define RESYNC_PERIOD_US (10 * 1000 * 1000)

/* ---------- I2C（觸控 + CH422G 共用） ---------- */
#define I2C_PORT        I2C_NUM_0
#define I2C_SDA         GPIO_NUM_8
#define I2C_SCL         GPIO_NUM_9
#define I2C_FREQ_HZ     400000
#define I2C_TIMEOUT_MS  100

/* ---------- CH422G IO 擴充 ---------- */
/* CH422G 沒有暫存器位址，「位址」本身就是命令：0x24 設模式，0x38 寫 EXIO0–7 輸出 */
#define CH422G_ADDR_MODE    0x24
#define CH422G_ADDR_OUTPUT  0x38
#define CH422G_MODE_IO_OE   0x01     /* EXIO0–7 設為推挽輸出 */
#define EXIO_TP_RST         (1 << 1) /* 觸控重置，低有效 */
#define EXIO_DISP_BL        (1 << 2) /* 背光 */
#define EXIO_LCD_RST        (1 << 3) /* LCD 重置，低有效 */
#define EXIO_SD_CS          (1 << 4) /* SD 卡 CS，低有效；SD 是 SPI2 上唯一的裝置，固定拉低（同官方範例） */
#define EXIO_USB_SEL        (1 << 5) /* 低 = GPIO19/20 走原生 USB；高 = 切給 CAN，USB 會失效 */

/* ---------- 觸控 GT911 ---------- */
#define TP_INT          GPIO_NUM_4

/* ---------- RGB LCD（ST7262，RGB565 16-bit 並列） ---------- */
#define LCD_PCLK_HZ     (16 * 1000 * 1000)
#define LCD_HSYNC       GPIO_NUM_46
#define LCD_VSYNC       GPIO_NUM_3
#define LCD_DE          GPIO_NUM_5
#define LCD_PCLK        GPIO_NUM_7
/* D0–D4 = B3–B7、D5–D10 = G2–G7、D11–D15 = R3–R7 */
static const int s_lcd_data_pins[16] = {
    14, 38, 18, 17, 10,
    39, 0, 45, 48, 47, 21,
    1, 2, 42, 41, 40,
};
#define LCD_BOUNCE_BUF_PX   (BOARD_LCD_H_RES * 20)   /* 20 行，同官方範例；越大越不怕匯流排忙 */

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_ch422g_mode;
static i2c_master_dev_handle_t s_ch422g_out;
static uint8_t s_exio_state;

static esp_err_t ch422g_write_outputs(uint8_t state)
{
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_ch422g_out, &state, 1, I2C_TIMEOUT_MS), TAG, "CH422G 寫輸出失敗");
    s_exio_state = state;
    return ESP_OK;
}

static esp_err_t i2c_and_expander_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_PORT,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c_bus), TAG, "I2C bus 初始化失敗");

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .scl_speed_hz = I2C_FREQ_HZ,
    };
    dev_cfg.device_address = CH422G_ADDR_MODE;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_ch422g_mode), TAG, "");
    dev_cfg.device_address = CH422G_ADDR_OUTPUT;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_ch422g_out), TAG, "");

    const uint8_t mode = CH422G_MODE_IO_OE;
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_ch422g_mode, &mode, 1, I2C_TIMEOUT_MS), TAG,
                        "CH422G 沒回應，檢查 I2C 接線");

    /* 背光關、LCD 與觸控都在重置中、USB_SEL 低（保留 USB）、SD CS 低 = 一直選取（v6 圖鑑讀 SD 卡） */
    return ch422g_write_outputs(0);
}

/* LCD 重置脈衝，時序同官方 Arduino 範例（低 10 ms → 高 → 等 100 ms） */
static esp_err_t lcd_reset(void)
{
    ESP_RETURN_ON_ERROR(ch422g_write_outputs(s_exio_state & ~EXIO_LCD_RST), TAG, "");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(ch422g_write_outputs(s_exio_state | EXIO_LCD_RST), TAG, "");
    vTaskDelay(pdMS_TO_TICKS(100));
    return ESP_OK;
}

/* GT911 重置：RST 低期間 INT 拉低 → I2C 位址 0x5D。時序同官方 Arduino 範例 */
static esp_err_t touch_reset(void)
{
    const gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << TP_INT,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&int_cfg), TAG, "");
    ESP_RETURN_ON_ERROR(gpio_set_level(TP_INT, 0), TAG, "");
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_RETURN_ON_ERROR(ch422g_write_outputs(s_exio_state & ~EXIO_TP_RST), TAG, "");
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_RETURN_ON_ERROR(ch422g_write_outputs(s_exio_state | EXIO_TP_RST), TAG, "");
    vTaskDelay(pdMS_TO_TICKS(200));

    /* 重置完成後放開 INT，交給 GT911 驅動（官方用 gpio_reset_pin） */
    return gpio_reset_pin(TP_INT);
}

static esp_err_t lcd_init(esp_lcd_panel_handle_t *out_panel)
{
    esp_lcd_rgb_panel_config_t cfg = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = LCD_PCLK_HZ,
            .h_res = BOARD_LCD_H_RES,
            .v_res = BOARD_LCD_V_RES,
            .hsync_pulse_width = 4,
            .hsync_back_porch = 8,
            .hsync_front_porch = 8,
            .vsync_pulse_width = 4,
            .vsync_back_porch = 8,
            .vsync_front_porch = 8,
            .flags.pclk_active_neg = 1,
        },
        .data_width = 16,
        .bits_per_pixel = 16,
        .num_fbs = 2,                              /* LVGL direct mode + 防撕裂 */
        .bounce_buffer_size_px = LCD_BOUNCE_BUF_PX, /* 從 PSRAM 搬到內部 RAM 再送出，減少畫面飄移 */
        .dma_burst_size = 64,
        .hsync_gpio_num = LCD_HSYNC,
        .vsync_gpio_num = LCD_VSYNC,
        .de_gpio_num = LCD_DE,
        .pclk_gpio_num = LCD_PCLK,
        .disp_gpio_num = GPIO_NUM_NC,
        .flags.fb_in_psram = 1,
    };
    for (int i = 0; i < 16; i++) {
        cfg.data_gpio_nums[i] = s_lcd_data_pins[i];
    }

    ESP_RETURN_ON_ERROR(esp_lcd_new_rgb_panel(&cfg, out_panel), TAG, "RGB 面板建立失敗");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(*out_panel), TAG, "");
    return esp_lcd_panel_init(*out_panel);
}

/*
 * LCD（VSYNC）和 GDMA（bounce buffer）中斷會配置在「建立面板的那顆核心」上。
 * Wi-Fi 的任務和中斷都在 Core 0，如果 LCD 中斷也在 Core 0，搬 bounce buffer
 * 會被 Wi-Fi 延遲而來不及，畫面就會錯位閃爍。所以在 Core 1 上建立面板。
 */
typedef struct {
    esp_lcd_panel_handle_t panel;
    esp_err_t err;
    TaskHandle_t caller;
} lcd_init_job_t;

static void lcd_init_task(void *arg)
{
    lcd_init_job_t *job = arg;
    job->err = lcd_init(&job->panel);
    xTaskNotifyGive(job->caller);
    vTaskDelete(NULL);
}

static esp_err_t lcd_init_on_core1(esp_lcd_panel_handle_t *out_panel)
{
    lcd_init_job_t job = {.caller = xTaskGetCurrentTaskHandle()};
    if (xTaskCreatePinnedToCore(lcd_init_task, "lcd_init", 4096, &job, 5, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    *out_panel = job.panel;
    return job.err;
}

static esp_err_t touch_init(esp_lcd_touch_handle_t *out_tp)
{
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    io_cfg.scl_speed_hz = I2C_FREQ_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(s_i2c_bus, &io_cfg, &io), TAG, "");

    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = BOARD_LCD_H_RES,
        .y_max = BOARD_LCD_V_RES,
        .rst_gpio_num = GPIO_NUM_NC, /* 重置走 CH422G，上面 touch_reset() 已做 */
        .int_gpio_num = GPIO_NUM_NC, /* 先用輪詢，省一個中斷 */
        .levels = {.reset = 0, .interrupt = 0},
        .flags = {.swap_xy = 0, .mirror_x = 0, .mirror_y = 0},
    };
    return esp_lcd_touch_new_i2c_gt911(io, &tp_cfg, out_tp);
}

void board_lcd_resync(void)
{
    if (s_panel) {
        esp_lcd_rgb_panel_restart(s_panel);   /* 只設旗標，真正重啟在下一個 VSYNC 中斷裡 */
    }
}

static void resync_timer_cb(void *arg)
{
    board_lcd_resync();
}

static void start_resync_timer(void)
{
    const esp_timer_create_args_t args = {.callback = resync_timer_cb, .name = "lcd_resync"};
    if (esp_timer_create(&args, &s_resync_timer) == ESP_OK) {
        esp_timer_start_periodic(s_resync_timer, RESYNC_PERIOD_US);
    }
}

esp_err_t board_set_backlight(bool on)
{
    uint8_t state = on ? (s_exio_state | EXIO_DISP_BL) : (s_exio_state & ~EXIO_DISP_BL);
    return ch422g_write_outputs(state);
}

static lv_indev_read_cb_t s_touch_read_orig;

static void touch_read_wrap(lv_indev_t *indev, lv_indev_data_t *data)
{
    s_touch_read_orig(indev, data);
    perf_touch_read(data->state == LV_INDEV_STATE_PRESSED);
}

esp_err_t board_init(lv_display_t **out_disp, lv_indev_t **out_touch)
{
    *out_disp = NULL;
    *out_touch = NULL;

    ESP_RETURN_ON_ERROR(i2c_and_expander_init(), TAG, "");
    ESP_RETURN_ON_ERROR(lcd_reset(), TAG, "");
    esp_err_t tp_reset_err = touch_reset();

    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(lcd_init_on_core1(&panel), TAG, "");

    s_panel = panel;

    /* LVGL 任務和 LCD 中斷都在 Core 1。
     * 不要把 LVGL 移到 Core 0：那樣 LVGL 繪圖和 bounce buffer 中斷會「同時」讀寫 PSRAM，
     * 中斷搬資料變慢、趕不上 LCD，畫面會整片往下捲而且停在那裡（實測發生過）。
     * 同一顆核心時，中斷一來 LVGL 就暫停，兩者不會搶 PSRAM。 */
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_affinity = 1;
    port_cfg.task_stack = 8192;
    ESP_RETURN_ON_ERROR(lvgl_port_init(&port_cfg), TAG, "LVGL port 初始化失敗");

    const lvgl_port_display_cfg_t disp_cfg = {
        .panel_handle = panel,
        .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES,
        .double_buffer = true,
        .hres = BOARD_LCD_H_RES,
        .vres = BOARD_LCD_V_RES,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = {.swap_xy = false, .mirror_x = false, .mirror_y = false},
        .flags = {
            .buff_dma = false,
            .buff_spiram = false,
            .swap_bytes = false,
            .full_refresh = false,
            .direct_mode = true,
        },
    };
    const lvgl_port_display_rgb_cfg_t rgb_cfg = {
        .flags = {.bb_mode = true, .avoid_tearing = true},
    };
    *out_disp = lvgl_port_add_disp_rgb(&disp_cfg, &rgb_cfg);
    ESP_RETURN_ON_FALSE(*out_disp, ESP_FAIL, TAG, "LVGL display 建立失敗");
    start_resync_timer();

    /* 觸控失敗不擋開機，方便先確認畫面 */
    esp_lcd_touch_handle_t tp = NULL;
    esp_err_t err = tp_reset_err;
    if (err == ESP_OK) {
        err = touch_init(&tp);
    }
    if (err == ESP_OK) {
        const lvgl_port_touch_cfg_t touch_cfg = {.disp = *out_disp, .handle = tp};
        *out_touch = lvgl_port_add_touch(&touch_cfg);
        if (*out_touch) {
            /* 包一層讀取函式，記下觸控讀取的頻率（/api/perf） */
            s_touch_read_orig = lv_indev_get_read_cb(*out_touch);
            lv_indev_set_read_cb(*out_touch, touch_read_wrap);
        }
    }
    if (*out_touch == NULL) {
        ESP_LOGW(TAG, "觸控初始化失敗（%s），只有畫面可用", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "板子初始化完成");
    return ESP_OK;
}

const uint16_t *board_screen_fb(void)
{
    void *fb[2] = {NULL, NULL};
    if (!s_panel || esp_lcd_rgb_panel_get_frame_buffer(s_panel, 2, &fb[0], &fb[1]) != ESP_OK) {
        return NULL;
    }
    /* direct mode 雙緩衝：LVGL 下一幀要畫的是 active，正在顯示的是另一個。
     * active 要等下一次重繪開始時才會從顯示中的那個同步，所以讀另一個。 */
    lv_display_t *disp = lv_display_get_default();
    lv_draw_buf_t *act = disp ? lv_display_get_buf_active(disp) : NULL;
    if (act && act->data == fb[0]) {
        return fb[1];
    }
    return fb[0];
}

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return s_i2c_bus;
}
