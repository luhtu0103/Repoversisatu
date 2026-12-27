/* Laporan kesehatan robot ke DevKit (tanpa biaya, tanpa Gemini).
 * Format satu baris lewat UART:
 *   STAT|<versi>|<uptime_detik>|<rssi>|<kanal>|<ram_bebas>|<ram_min>|<psram_bebas>|<ws 0/1>|<putus_sejak_boot>
 *   EVT|<jenis>|<rssi>|<ram_bebas>|<ws 0/1>[|<keterangan>]
 * Keterangan: wifi_putus -> "r<kode alasan Wi-Fi>";
 *             gemini_putus -> "<sumber>:<errno>:<kode tutup>:<lama sesi detik>:<aktivitas>"
 *
 * "Catatan terakhir" (kotak hitam): tiap 0,1 detik robot menyimpan beberapa angka kecil di memori RTC
 * (selamat dari restart watchdog/crash). Setelah nyala lagi, angka itu dikirim sebagai kejadian:
 *   wd_<wajah>_s<n>_a<n>  -> wajah saat jatuh (bicara/mikir/tidur/lain);
 *                            s = berapa kali 0,1 detik berturut-turut tugas "speaker_id" tidak istirahat,
 *                            a = sama untuk tugas "audio_task". Angka besar (mis. 50) = tugas itu menghabiskan CPU.
 *   wd_naik_<n>s          -> robot sudah menyala berapa detik sebelum jatuh.
 */
#include "robot_stats.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_ota_ops.h"
#include "esp_heap_caps.h"
#include "uart_control.h"
#include "display.h"

static const char *TAG = "robot_stats";

static volatile bool s_ws_up = false;
static volatile unsigned s_drops = 0;
static volatile bool s_started = false;
static volatile int s_wifi_reason = 0;
static volatile int s_close_code = 0;
static volatile int64_t s_ws_up_since_us = 0;
static volatile int32_t s_mic_peak = 0;   /* puncak |sampel| dalam jendela 1 menit */
static volatile int32_t s_mic_clip = 0;   /* jumlah sampel >= 32000 (nyaris pecah) */

/* ---- Kotak hitam: bertahan lewat restart (memori RTC tidak dihapus saat watchdog/crash) ---- */
typedef struct {
    uint32_t magic;
    uint32_t up_s;        /* detik sejak nyala pada sampel terakhir */
    uint16_t sid_run;     /* x0,1 detik berturut-turut speaker_id tidak istirahat */
    uint16_t aud_run;     /* idem audio_task */
    uint8_t face;         /* wajah (face_get_state) pada sampel terakhir */
    uint8_t ws;           /* Gemini tersambung? */
    uint8_t pad0;
    uint8_t pad1;
} crumb_t;
static const uint32_t CRUMB_MAGIC = 0x4B524F42u;
static RTC_NOINIT_ATTR crumb_t s_crumb;
static crumb_t s_prev;            /* salinan dari nyala sebelumnya */
static bool s_prev_ok = false;

/* Jalan sebelum app_main: ambil catatan nyala sebelumnya, lalu mulai catatan baru. */
static void __attribute__((constructor)) crumb_capture(void)
{
    if (s_crumb.magic == CRUMB_MAGIC) {
        s_prev = s_crumb;
        s_prev_ok = true;
    }
    memset(&s_crumb, 0, sizeof(s_crumb));
    s_crumb.magic = CRUMB_MAGIC;
}

static bool task_busy(const char *name)
{
    TaskHandle_t h = xTaskGetHandle(name);
    if (!h) return false;
    const eTaskState st = eTaskGetState(h);
    return st == eRunning || st == eReady;
}

static void crumb_task(void *arg)
{
    (void)arg;
    uint16_t sid = 0, aud = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (task_busy("speaker_id")) { if (sid < 999) ++sid; } else sid = 0;
        if (task_busy("audio_task")) { if (aud < 999) ++aud; } else aud = 0;
        s_crumb.up_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
        s_crumb.sid_run = sid;
        s_crumb.aud_run = aud;
        s_crumb.face = (uint8_t)face_get_state();
        s_crumb.ws = s_ws_up ? 1 : 0;
    }
}

static int current_rssi(int *channel)
{
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        if (channel) *channel = ap.primary;
        return ap.rssi;
    }
    if (channel) *channel = 0;
    return 0;   /* 0 = tidak tersambung */
}

static void send_event(const char *kind, const char *detail)
{
    char line[160];
    int ch = 0;
    int rssi = current_rssi(&ch);
    snprintf(line, sizeof(line), "EVT|%s|%d|%u|%d|%s", kind, rssi,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), s_ws_up ? 1 : 0,
             detail ? detail : "");
    uart_control_send(line);
}

static const char *activity_name(void)
{
    switch (face_get_state()) {
        case FACE_SPEAKING: return "bicara";
        case FACE_THINKING: return "mikir";
        case FACE_SLEEP:    return "tidur";
        default:            return "lain";
    }
}

static const char *face_name_of(uint8_t f)
{
    if (f == (uint8_t)FACE_SPEAKING) return "bicara";
    if (f == (uint8_t)FACE_THINKING) return "mikir";
    if (f == (uint8_t)FACE_SLEEP)    return "tidur";
    return "lain";
}

/* Kirim catatan kotak hitam jika nyala ini akibat watchdog/crash. */
static void report_crumb(esp_reset_reason_t r)
{
    const bool bad = (r == ESP_RST_TASK_WDT || r == ESP_RST_INT_WDT || r == ESP_RST_WDT || r == ESP_RST_PANIC);
    if (!bad || !s_prev_ok) return;
    char kind[28];
    snprintf(kind, sizeof(kind), "wd_%s_s%u_a%u", face_name_of(s_prev.face),
             (unsigned)s_prev.sid_run, (unsigned)s_prev.aud_run);
    send_event(kind, "");
    unsigned up = s_prev.up_s > 99999u ? 99999u : (unsigned)s_prev.up_s;
    snprintf(kind, sizeof(kind), "wd_naik_%us", up);
    send_event(kind, "");
}

static void send_stat(void)
{
    char ver[24] = "?";
    const esp_app_desc_t *d = esp_app_get_description();
    if (d) {
        size_t j = 0;
        for (size_t i = 0; d->version[i] && j < sizeof(ver) - 1; ++i) {
            char c = d->version[i];
            if (c != '|' && c >= 0x20) ver[j++] = c;
        }
        ver[j] = '\0';
    }
    int ch = 0;
    int rssi = current_rssi(&ch);
    const int32_t mic_peak = s_mic_peak, mic_clip = s_mic_clip;
    s_mic_peak = 0;
    s_mic_clip = 0;
    char line[220];
    snprintf(line, sizeof(line), "STAT|%s|%lu|%d|%d|%u|%u|%u|%d|%u|%ld|%ld", ver,
             (unsigned long)(esp_timer_get_time() / 1000000LL), rssi, ch,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             s_ws_up ? 1 : 0, s_drops, (long)mic_peak, (long)mic_clip);
    uart_control_send(line);
}

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:   return "boot_listrik";
        case ESP_RST_SW:        return "boot_restart";
        case ESP_RST_PANIC:     return "boot_crash";
        case ESP_RST_INT_WDT:   return "boot_wdt";
        case ESP_RST_TASK_WDT:  return "boot_wdt";
        case ESP_RST_WDT:       return "boot_wdt";
        case ESP_RST_BROWNOUT:  return "boot_brownout";
        default:                return "boot_lain";
    }
}

static volatile int s_wifi_drop_pending = 0;

static void wifi_event_cb(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    /* Jalan di task event (stack kecil): hanya tandai. Task laporan yang mengirim. */
    if (id == WIFI_EVENT_STA_DISCONNECTED) {
        if (data) s_wifi_reason = ((wifi_event_sta_disconnected_t *)data)->reason;
        s_wifi_drop_pending = s_wifi_drop_pending + 1;
    }
}

static void stats_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(8000));
    const esp_reset_reason_t rr = esp_reset_reason();
    send_event(reset_name(rr), "");
    report_crumb(rr);
    s_wifi_drop_pending = 0;
    int ticks = 52;   /* laporan pertama beberapa detik setelah boot */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (s_wifi_drop_pending > 0) {
            s_wifi_drop_pending = 0;
            char det[16];
            snprintf(det, sizeof(det), "r%d", (int)s_wifi_reason);
            send_event("wifi_putus", det);
        }
        if (++ticks >= 60) {
            ticks = 0;
            send_stat();
        }
    }
}

void robot_stats_start(void)
{
    if (s_started) return;
    s_started = true;
    esp_err_t e = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_event_cb, NULL);
    if (e != ESP_OK) ESP_LOGW(TAG, "Pantau Wi-Fi gagal didaftarkan: %d", (int)e);
    if (xTaskCreate(stats_task, "robot_stats", 3072, NULL, 1, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Task laporan tidak bisa dibuat");
        s_started = false;
    }
    /* Kotak hitam: prioritas tinggi supaya tetap sempat mencatat walau tugas lain sibuk. Murah (10x/detik). */
    if (xTaskCreate(crumb_task, "crumb", 2560, NULL, 22, NULL) != pdPASS)
        ESP_LOGW(TAG, "Catatan terakhir (kotak hitam) tidak bisa dimulai");
}

void robot_stats_ws_state(bool connected)
{
    if (connected && !s_ws_up) s_ws_up_since_us = esp_timer_get_time();
    s_ws_up = connected;
}

void robot_stats_mic_feed(const int16_t *samples, size_t count)
{
    if (!samples || count == 0) return;
    int32_t peak = 0, clip = 0;
    for (size_t i = 0; i < count; ++i) {
        int32_t v = samples[i];
        if (v < 0) v = -v;
        if (v > peak) peak = v;
        if (v >= 32000) ++clip;
    }
    if (peak > s_mic_peak) s_mic_peak = peak;
    if (clip > 0) s_mic_clip = s_mic_clip + clip;
}

void robot_stats_note_close_code(int code)
{
    s_close_code = code;
}

void robot_stats_note_ws_drop(const char *src, int code)
{
    if (!s_started || !s_ws_up) return;   /* hitung sekali per putus (ERROR lalu DISCONNECTED tidak dobel) */
    s_ws_up = false;
    s_drops = s_drops + 1;
    long sesi = 0;
    if (s_ws_up_since_us > 0) sesi = (long)((esp_timer_get_time() - s_ws_up_since_us) / 1000000LL);
    char det[64];
    snprintf(det, sizeof(det), "%s:%d:%d:%ld:%s", (src && src[0]) ? src : "x", code,
             (int)s_close_code, sesi, activity_name());
    s_close_code = 0;
    send_event("gemini_putus", det);
}

void robot_stats_event(const char *kind)
{
    if (!kind || !kind[0]) return;
    char safe[24];
    size_t j = 0;
    for (size_t i = 0; kind[i] && j < sizeof(safe) - 1; ++i) {
        char c = kind[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') safe[j++] = c;
    }
    safe[j] = '\0';
    if (j) send_event(safe, "");
}
