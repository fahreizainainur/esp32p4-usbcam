#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "usb/usb_host.h"
#include "usb/uvc_host.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "USBCAM_WEB";

// ---- WiFi Station: ESP32-P4 dan laptop tersambung ke WiFi yang sama ----
#define WIFI_STA_SSID "YOUR_WIFI_SSID"
#define WIFI_STA_PASS "YOUR_WIFI_PASSWORD"
#define WIFI_RETRY_DELAY_MS 3000

// Batas FPS yang dikirim ke browser. Kamera tetap 30 fps, frame kelebihan
// dilewati. Turunkan jika stream masih tersendat (bandwidth WiFi kurang).
#define STREAM_MAX_FPS 15

#define STREAM_PART_BOUNDARY "123456789000000000000987654321"

static const char *_STREAM_CONTENT_TYPE =
    "multipart/x-mixed-replace;boundary=" STREAM_PART_BOUNDARY;
// Boundary + header part digabung jadi satu chunk agar paket TCP lebih sedikit
static const char *_STREAM_PART_HDR =
    "\r\n--" STREAM_PART_BOUNDARY "\r\n"
    "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static char s_ip_str[16] = "0.0.0.0";
static volatile bool s_wifi_connected = false;

static httpd_handle_t s_httpd = NULL;
static httpd_handle_t s_stream_httpd = NULL;

// ---- USB UVC ----
#define UVC_USB_HOST_PRIORITY 15
#define UVC_FRAME_BUF_SIZE                                                     \
  (1024 * 1024) // Maks ukuran 1 frame MJPEG yang diterima
#define FRAME_WAIT_TIMEOUT_MS 1500
#define NO_FRAME_WATCHDOG_MS 5000 // stream dianggap gagal jika tidak ada frame

// Catatan: banyak webcam di High-Speed memilih endpoint isochronous
// "high-bandwidth" (>1024 B/microframe, mis. 3072) yang belum didukung host
// ESP32-P4 di IDF v6.0.2 (stream terbuka tapi tidak ada frame). Driver UVC
// lokal di components/usb_host_uvc sudah ditambal agar melewati endpoint itu.
// Opsi fsls_only (paksa Full-Speed) belum didukung IDF v6.0.2.

typedef struct {
  uint16_t w;
  uint16_t h;
  float fps;
} uvc_mode_t;

// Dicoba berurutan sampai ada yang didukung kamera USB
static const uvc_mode_t k_uvc_modes[] = {
    {640, 480, 30}, {640, 480, 15}, {1280, 720, 15},
    {800, 600, 15}, {320, 240, 30},
};

static volatile bool s_cam_connected = false;
static uvc_mode_t s_cam_mode = {0};

// Frame MJPEG terbaru dari kamera (dilindungi s_uvc_mutex)
static uint8_t *s_uvc_frame_buf = NULL;
static size_t s_uvc_frame_len = 0;
static volatile uint32_t s_frame_seq = 0; // naik setiap ada frame baru
static SemaphoreHandle_t s_uvc_mutex = NULL;

// ---- Penghitung FPS (frame yang benar-benar diterima dari kamera) ----
static uint32_t s_fps_frame_count = 0;
static int64_t s_fps_window_start_us = 0;
static volatile float s_cam_fps = 0.0f;

static void fps_tick(void) {
  int64_t now = esp_timer_get_time();
  if (s_fps_window_start_us == 0) {
    s_fps_window_start_us = now;
  }
  s_fps_frame_count++;
  int64_t elapsed = now - s_fps_window_start_us;
  if (elapsed >= 1000000) {
    s_cam_fps = (float)s_fps_frame_count * 1000000.0f / (float)elapsed;
    s_fps_frame_count = 0;
    s_fps_window_start_us = now;
  }
}

static void fps_reset(void) {
  s_fps_frame_count = 0;
  s_fps_window_start_us = 0;
  s_cam_fps = 0.0f;
}

// ---- Penghitung FPS stream (frame yang benar-benar terkirim ke browser) ----
static portMUX_TYPE s_stream_fps_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_stream_frame_count = 0;
static int64_t s_stream_window_start_us = 0;
static volatile float s_stream_fps = 0.0f;
static volatile int s_stream_clients = 0;

static void stream_fps_tick(void) {
  int64_t now = esp_timer_get_time();
  taskENTER_CRITICAL(&s_stream_fps_lock);
  if (s_stream_window_start_us == 0) {
    s_stream_window_start_us = now;
  }
  s_stream_frame_count++;
  int64_t elapsed = now - s_stream_window_start_us;
  if (elapsed >= 1000000) {
    s_stream_fps = (float)s_stream_frame_count * 1000000.0f / (float)elapsed;
    s_stream_frame_count = 0;
    s_stream_window_start_us = now;
  }
  taskEXIT_CRITICAL(&s_stream_fps_lock);
}

// Handler Halaman Utama Web (HTML Player)
static esp_err_t index_handler(httpd_req_t *req) {
  static const char index_html[] =
      "<!DOCTYPE html>"
      "<html lang='id'>"
      "<head>"
      "<meta charset='UTF-8'>"
      "<meta name='viewport' content='width=device-width, initial-scale=1.0'>"
      "<title>PurrStation - USB Camera Stream</title>"
      "<style>"
      "  body { font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', "
      "Roboto, sans-serif; background: #0f172a; color: #f8fafc; margin: 0; "
      "display: flex; flex-direction: column; align-items: center; min-height: "
      "100vh; padding: 20px; box-sizing: border-box; }"
      "  .card { background: #1e293b; border-radius: 16px; padding: 20px; "
      "box-shadow: 0 10px 25px rgba(0,0,0,0.5); max-width: 900px; width: 100%; "
      "text-align: center; border: 1px solid #334155; }"
      "  h1 { font-size: 1.5rem; margin-top: 0; color: #38bdf8; }"
      "  .badge { display: inline-flex; align-items: center; gap: 6px; "
      "padding: 4px 12px; border-radius: 9999px; font-size: 0.85rem; "
      "font-weight: bold; margin-bottom: 16px; }"
      "  .badge.on { background: rgba(34,197,94,0.2); color: #4ade80; }"
      "  .badge.off { background: rgba(248,113,113,0.2); color: #f87171; }"
      "  .dot { width: 8px; height: 8px; border-radius: 50%; background: "
      "currentColor; }"
      "  .badge.on .dot { animation: pulse 1.5s infinite; }"
      "  @keyframes pulse { 0%, 100% { opacity: 1; transform: scale(1); } 50% "
      "{ opacity: 0.4; transform: scale(0.8); } }"
      "  .video-container { width: 100%; min-height: 360px; border-radius: "
      "12px; overflow: hidden; background: #020617; border: 2px solid #475569; "
      "position: relative; display: flex; justify-content: center; "
      "align-items: center; }"
      "  img { width: 100%; max-height: 70vh; object-fit: contain; display: "
      "block; }"
      "  .stats { display: flex; gap: 10px; justify-content: center; "
      "margin-top: 14px; }"
      "  .stat { background: #0f172a; border: 1px solid #334155; "
      "border-radius: "
      "10px; padding: 8px 16px; min-width: 120px; }"
      "  .stat small { display: block; font-size: 0.75rem; color: #94a3b8; }"
      "  .stat b { font-size: 1.1rem; color: #38bdf8; }"
      "  .btn-group { margin-top: 14px; display: flex; gap: 10px; "
      "justify-content: center; }"
      "  button, a.btn { background: #0284c7; color: white; border: none; "
      "padding: 8px 18px; border-radius: 8px; font-size: 0.9rem; cursor: "
      "pointer; text-decoration: none; display: inline-block; transition: "
      "0.2s; }"
      "  button:hover, a.btn:hover { background: #0369a1; }"
      "  .footer { margin-top: 16px; font-size: 0.85rem; color: #94a3b8; }"
      "</style>"
      "</head>"
      "<body>"
      "  <div class='card'>"
      "    <h1>PurrStation USB Camera Viewer</h1>"
      "    <div id='badge' class='badge off'><span class='dot'></span>"
      "<span id='badge-txt'>MEMUAT...</span></div>"
      "    <div class='video-container'>"
      "      <img id='stream-view' src='' alt='' "
      "onerror='setTimeout(reloadStream, 1500)'>"
      "      <div id='overlay' style='position:absolute;inset:0;display:flex;"
      "align-items:center;justify-content:center;color:#94a3b8;"
      "font-size:1rem;padding:20px;'>Menunggu kamera USB... "
      "(lihat log serial)</div>"
      "    </div>"
      "    <div class='stats'>"
      "      <div class='stat'><small>Resolusi</small><b "
      "id='st-res'>-</b></div>"
      "      <div class='stat'><small>FPS Kamera</small><b "
      "id='st-fps'>-</b></div>"
      "      <div class='stat'><small>FPS Stream</small><b "
      "id='st-sfps'>-</b></div>"
      "    </div>"
      "    <div class='btn-group'>"
      "      <button onclick='reloadStream()'>Reload Stream</button>"
      "      <a class='btn' href='/capture' target='_blank'>Snapshot Foto "
      "(/capture)</a>"
      "    </div>"
      "    <div class='footer'>Board: Waveshare ESP32-P4 &middot; Kamera USB "
      "UVC (MJPEG)</div>"
      "  </div>"
      "  <script>"
      "    const streamUrl = 'http://' + window.location.hostname + "
      "':81/stream';"
      "    let wasConnected = null;"
      "    function reloadStream() {"
      "      document.getElementById('stream-view').src = streamUrl + '?t=' + "
      "Date.now();"
      "    }"
      "    async function pollStatus() {"
      "      try {"
      "        const d = await (await fetch('/status')).json();"
      "        const b = document.getElementById('badge');"
      "        b.className = 'badge ' + (d.connected ? 'on' : 'off');"
      "        document.getElementById('badge-txt').textContent = d.connected "
      "? "
      "'KAMERA USB TERHUBUNG' : 'KAMERA USB BELUM DICOLOK';"
      "        document.getElementById('st-res').textContent = d.connected ? "
      "d.res : '-';"
      "        document.getElementById('st-fps').textContent = d.connected ? "
      "d.fps.toFixed(1) + ' / ' + d.target_fps : '-';"
      "        document.getElementById('st-sfps').textContent = d.connected ? "
      "d.stream_fps.toFixed(1) + ' / ' + d.stream_max : '-';"
      "        document.getElementById('overlay').style.display = d.connected ? "
      "'none' : 'flex';"
      "        if (d.connected && wasConnected === false) reloadStream();"
      "        wasConnected = d.connected;"
      "      } catch (e) {}"
      "    }"
      "    window.addEventListener('load', () => { "
      "pollStatus().then(reloadStream); "
      "setInterval(pollStatus, 1000); });"
      "  </script>"
      "</body>"
      "</html>";

  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, index_html, HTTPD_RESP_USE_STRLEN);
}

// Handler status kamera (/status): koneksi, resolusi, FPS
static esp_err_t status_handler(httpd_req_t *req) {
  char resp[224];
  snprintf(
      resp, sizeof(resp),
      "{\"connected\":%s,\"res\":\"%ux%u\",\"fps\":%.2f,\"target_fps\":%.0f,"
      "\"stream_fps\":%.2f,\"stream_max\":%d,\"clients\":%d}",
      s_cam_connected ? "true" : "false", s_cam_mode.w, s_cam_mode.h,
      s_cam_connected ? s_cam_fps : 0.0f, s_cam_mode.fps,
      s_stream_clients > 0 ? s_stream_fps : 0.0f, STREAM_MAX_FPS,
      s_stream_clients);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

// Tunggu frame yang lebih baru dari *last_seq lalu salin ke buffer milik
// pemanggil. Setiap client punya buffer sendiri sehingga beberapa client
// bisa streaming bersamaan tanpa saling menimpa.
static esp_err_t get_latest_frame(uint8_t *dst, size_t dst_size,
                                  size_t *out_len, uint32_t *last_seq) {
  if (!s_cam_connected) {
    vTaskDelay(pdMS_TO_TICKS(200));
    return ESP_ERR_INVALID_STATE;
  }

  int waited = 0;
  while (s_frame_seq == *last_seq) {
    if (waited >= FRAME_WAIT_TIMEOUT_MS || !s_cam_connected) {
      return ESP_ERR_TIMEOUT;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
    waited += 5;
  }

  esp_err_t err = ESP_ERR_TIMEOUT;
  if (xSemaphoreTake(s_uvc_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    if (s_uvc_frame_len > 0 && s_uvc_frame_len <= dst_size) {
      memcpy(dst, s_uvc_frame_buf, s_uvc_frame_len);
      *out_len = s_uvc_frame_len;
      *last_seq = s_frame_seq;
      err = ESP_OK;
    } else {
      err = ESP_ERR_INVALID_SIZE;
    }
    xSemaphoreGive(s_uvc_mutex);
  }
  return err;
}

// Handler Snapshot Foto Tunggal (/capture)
static esp_err_t capture_handler(httpd_req_t *req) {
  uint8_t *buf = heap_caps_malloc(UVC_FRAME_BUF_SIZE, MALLOC_CAP_SPIRAM);
  if (!buf) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  size_t len = 0;
  uint32_t seq = s_frame_seq; // tunggu frame berikutnya agar foto selalu baru
  esp_err_t ret = get_latest_frame(buf, UVC_FRAME_BUF_SIZE, &len, &seq);
  if (ret != ESP_OK || len == 0) {
    free(buf);
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_send(req, "Kamera USB belum siap", HTTPD_RESP_USE_STRLEN);
  }

  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition",
                     "inline; filename=capture.jpg");
  ret = httpd_resp_send(req, (const char *)buf, len);
  free(buf);
  return ret;
}

// Handler MJPEG Video Stream (/stream)
static esp_err_t stream_handler(httpd_req_t *req) {
  esp_err_t res = httpd_resp_set_type(req, _STREAM_CONTENT_TYPE);
  if (res != ESP_OK)
    return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  ESP_LOGI(TAG, "Request /stream masuk (kamera %s)",
           s_cam_connected ? "terhubung" : "BELUM terhubung, menunggu...");

  uint8_t *buf = heap_caps_malloc(UVC_FRAME_BUF_SIZE, MALLOC_CAP_SPIRAM);
  if (!buf) {
    ESP_LOGE(TAG, "Gagal alokasi buffer stream untuk client");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  s_stream_clients++;
  ESP_LOGI(TAG, "Client connected ke live /stream! (client aktif: %d)",
           s_stream_clients);
  char part_buf[160];
  uint32_t seq = 0;
  const int64_t min_interval_us = 1000000 / STREAM_MAX_FPS;
  int64_t last_send_us = 0;

  while (1) {
    // Batasi FPS kirim: tunggu sisa waktu interval, lalu ambil frame terbaru
    int64_t since = esp_timer_get_time() - last_send_us;
    if (since < min_interval_us) {
      vTaskDelay(pdMS_TO_TICKS((min_interval_us - since) / 1000 + 1));
    }

    size_t len = 0;
    if (get_latest_frame(buf, UVC_FRAME_BUF_SIZE, &len, &seq) != ESP_OK ||
        len == 0) {
      continue; // kamera belum siap / dicabut: tunggu tanpa memutus client
    }
    last_send_us = esp_timer_get_time();

    size_t hlen = snprintf(part_buf, sizeof(part_buf), _STREAM_PART_HDR,
                           (unsigned int)len);
    res = httpd_resp_send_chunk(req, part_buf, hlen);
    if (res != ESP_OK)
      break;

    res = httpd_resp_send_chunk(req, (const char *)buf, len);
    if (res != ESP_OK)
      break;

    stream_fps_tick();
  }

  free(buf);
  s_stream_clients--;
  ESP_LOGI(TAG, "Client disconnected dari /stream (client aktif: %d)",
           s_stream_clients);
  return res;
}

// /favicon.ico: balas kosong agar browser tidak memicu warning 404 di log
static esp_err_t favicon_handler(httpd_req_t *req) {
  httpd_resp_set_status(req, "204 No Content");
  return httpd_resp_send(req, NULL, 0);
}

// Start HTTP Web Server
static void start_webserver(void) {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;
  config.max_uri_handlers = 8;
  config.stack_size = 8192;
  config.lru_purge_enable = true;

  httpd_uri_t index_uri = {
      .uri = "/", .method = HTTP_GET, .handler = index_handler};
  httpd_uri_t capture_uri = {
      .uri = "/capture", .method = HTTP_GET, .handler = capture_handler};
  httpd_uri_t status_uri = {
      .uri = "/status", .method = HTTP_GET, .handler = status_handler};

  if (httpd_start(&s_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(s_httpd, &index_uri);
    httpd_register_uri_handler(s_httpd, &capture_uri);
    httpd_register_uri_handler(s_httpd, &status_uri);
    httpd_uri_t favicon_uri = {
        .uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler};
    httpd_register_uri_handler(s_httpd, &favicon_uri);
    ESP_LOGI(TAG, "Web Server utama berjalan di port 80!");
  }

  // Server stream dipisah ke port 81 agar halaman & /status tetap responsif
  httpd_config_t stream_config = HTTPD_DEFAULT_CONFIG();
  stream_config.server_port = 81;
  stream_config.ctrl_port = 32769;
  stream_config.max_uri_handlers = 4;
  stream_config.stack_size = 8192;
  stream_config.lru_purge_enable = true;
  // Default 5 detik: saat WiFi sesaat lambat, send timeout memutus stream
  // (gambar hilang lalu reload). Diperpanjang agar stream bertahan.
  stream_config.send_wait_timeout = 15;
  stream_config.recv_wait_timeout = 15;

  httpd_uri_t stream_uri = {
      .uri = "/stream", .method = HTTP_GET, .handler = stream_handler};

  if (httpd_start(&s_stream_httpd, &stream_config) == ESP_OK) {
    httpd_register_uri_handler(s_stream_httpd, &stream_uri);
    ESP_LOGI(TAG, "Stream Server berjalan di port 81!");
  }
}

// ======================= USB UVC =======================
// Diagnostik frame: berapa frame diterima / ditolak (untuk log serial)
static volatile uint32_t s_frames_ok = 0;
static volatile uint32_t s_frames_bad_size = 0;
static volatile uint32_t s_frames_bad_soi = 0;

// Mode MJPEG terbaik yang dilaporkan kamera saat dicolok (dari descriptor)
static volatile bool s_has_detected_mode = false;
static uvc_mode_t s_detected_mode = {0};
static volatile int s_dev_connected_events = 0;

static const char *uvc_format_name(enum uvc_host_stream_format f) {
  switch (f) {
  case UVC_VS_FORMAT_MJPEG: return "MJPEG";
  case UVC_VS_FORMAT_YUY2: return "YUY2";
  case UVC_VS_FORMAT_H264: return "H264";
  case UVC_VS_FORMAT_H265: return "H265";
  case UVC_VS_FORMAT_NV12: return "NV12";
  default: return "LAIN";
  }
}

// Skor pemilihan resolusi: 640x480 paling diutamakan, lalu yang terdekat
// dengannya dan tidak lebih besar dari 1280x720.
static int uvc_mode_score(unsigned w, unsigned h) {
  if (w == 640 && h == 480) return 0;
  if (w > 1280 || h > 720) return 1000000 + (int)(w * h);
  int diff = (int)(w * h) - 640 * 480;
  return 10 + (diff < 0 ? -diff : diff) / 1000;
}

// Callback driver UVC: kamera UVC dicolok. Cetak semua format yang didukung
// dan pilih mode MJPEG terbaik.
static void uvc_driver_event_cb(const uvc_host_driver_event_data_t *event, void *ctx) {
  if (event->type != UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) {
    return;
  }
  s_dev_connected_events++;
  uint8_t addr = event->device_connected.dev_addr;
  uint8_t idx = event->device_connected.uvc_stream_index;
  size_t n = event->device_connected.frame_info_num;
  ESP_LOGI(TAG, "Kamera UVC terdeteksi (addr=%u, stream=%u), %u format frame:", addr,
           idx, (unsigned)n);
  if (n == 0) {
    return;
  }

  uvc_host_frame_info_t *list = calloc(n, sizeof(uvc_host_frame_info_t));
  if (!list) {
    return;
  }
  if (uvc_host_get_frame_list(addr, idx, (uvc_host_frame_info_t(*)[])list, &n) == ESP_OK) {
    int best = -1, best_score = 0x7fffffff;
    for (size_t i = 0; i < n; i++) {
      float fps = list[i].default_interval ? 10000000.0f / list[i].default_interval : 0;
      ESP_LOGI(TAG, "  [%u] %s %ux%u @%.0f fps", (unsigned)i, uvc_format_name(list[i].format),
               list[i].h_res, list[i].v_res, fps);
      if (list[i].format == UVC_VS_FORMAT_MJPEG) {
        int sc = uvc_mode_score(list[i].h_res, list[i].v_res);
        if (sc < best_score) {
          best_score = sc;
          best = (int)i;
        }
      }
    }
    if (best >= 0) {
      s_detected_mode.w = list[best].h_res;
      s_detected_mode.h = list[best].v_res;
      s_detected_mode.fps = list[best].default_interval
                                ? 10000000.0f / list[best].default_interval
                                : 30.0f;
      s_has_detected_mode = true;
      ESP_LOGI(TAG, "Mode dipilih: MJPEG %ux%u@%.0ffps", s_detected_mode.w,
               s_detected_mode.h, s_detected_mode.fps);
    } else {
      ESP_LOGE(TAG, "Kamera ini TIDAK mendukung MJPEG! Program ini hanya mendukung MJPEG.");
    }
  } else {
    ESP_LOGW(TAG, "Gagal membaca daftar format kamera");
  }
  free(list);
}

// Callback frame dari driver UVC (dipanggil dari task driver, bukan ISR)
static bool uvc_frame_cb(const uvc_host_frame_t *frame, void *user_ctx) {
  if (frame->data_len < 2 || frame->data_len > UVC_FRAME_BUF_SIZE) {
    s_frames_bad_size++;
    return true; // kembalikan frame ke driver
  }
  // Lewati frame MJPEG yang korup (harus diawali SOI 0xFFD8)
  if (frame->data[0] != 0xFF || frame->data[1] != 0xD8) {
    s_frames_bad_soi++;
    return true;
  }
  if (s_frames_ok++ == 0) {
    ESP_LOGI(TAG, "Frame MJPEG pertama diterima (%u byte)", (unsigned)frame->data_len);
  }
  fps_tick();
  if (xSemaphoreTake(s_uvc_mutex, 0) == pdTRUE) {
    memcpy(s_uvc_frame_buf, frame->data, frame->data_len);
    s_uvc_frame_len = frame->data_len;
    s_frame_seq++;
    xSemaphoreGive(s_uvc_mutex);
  }
  return true; // data sudah disalin, frame langsung dikembalikan
}

static void uvc_stream_event_cb(const uvc_host_stream_event_data_t *event,
                                void *user_ctx) {
  switch (event->type) {
  case UVC_HOST_TRANSFER_ERROR:
    ESP_LOGE(TAG, "USB transfer error, err_no=%i", event->transfer_error.error);
    break;
  case UVC_HOST_DEVICE_DISCONNECTED:
    ESP_LOGW(TAG, "Kamera USB dicabut");
    s_cam_connected = false;
    s_has_detected_mode = false;
    s_dev_connected_events = 0;
    fps_reset();
    uvc_host_stream_close(event->device_disconnected.stream_hdl);
    break;
  case UVC_HOST_FRAME_BUFFER_OVERFLOW:
    ESP_LOGW(TAG, "Frame buffer overflow");
    break;
  case UVC_HOST_FRAME_BUFFER_UNDERFLOW:
    ESP_LOGW(TAG, "Frame buffer underflow");
    break;
  default:
    ESP_LOGW(TAG, "Event UVC tidak dikenal: %d", event->type);
    break;
  }
}

static void usb_lib_task(void *arg) {
  while (1) {
    uint32_t event_flags;
    usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
    if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
      usb_host_device_free_all();
    }
  }
}

// Task yang menunggu kamera USB dicolok, membuka stream, dan membuka ulang
// otomatis jika kamera dicabut lalu dicolok lagi.
static void uvc_manager_task(void *arg) {
  while (1) {
    if (s_cam_connected) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    // Urutan percobaan: mode hasil deteksi descriptor dulu, lalu daftar tetap
    const size_t n_fixed = sizeof(k_uvc_modes) / sizeof(k_uvc_modes[0]);
    uvc_mode_t tries[1 + sizeof(k_uvc_modes) / sizeof(k_uvc_modes[0])];
    size_t n_tries = 0;
    if (s_has_detected_mode) {
      tries[n_tries++] = s_detected_mode;
    }
    for (size_t i = 0; i < n_fixed; i++) {
      const uvc_mode_t *k = &k_uvc_modes[i];
      if (s_has_detected_mode && k->w == s_detected_mode.w &&
          k->h == s_detected_mode.h && k->fps == s_detected_mode.fps) {
        continue; // sudah ada di urutan pertama
      }
      tries[n_tries++] = *k;
    }

    // Mode yang sebelumnya terbuka tapi tidak menghasilkan frame dilewati.
    // Direset saat kamera dicabut (dicolok ulang = mulai dari awal lagi).
    static size_t s_skip = 0;
    if (s_dev_connected_events == 0 || s_skip >= n_tries) {
      s_skip = 0;
    }

    uvc_host_stream_hdl_t stream = NULL;
    for (size_t i = s_skip; i < n_tries; i++) {
      const uvc_mode_t *m = &tries[i];
      uvc_host_stream_config_t cfg = {
          .event_cb = uvc_stream_event_cb,
          .frame_cb = uvc_frame_cb,
          .user_ctx = NULL,
          .usb =
              {
                  .vid = UVC_HOST_ANY_VID,
                  .pid = UVC_HOST_ANY_PID,
                  .uvc_stream_index = 0,
              },
          .vs_format =
              {
                  .h_res = m->w,
                  .v_res = m->h,
                  .fps = m->fps,
                  .format = UVC_VS_FORMAT_MJPEG,
              },
          .advanced =
              {
                  .frame_size = 0, // pakai dwMaxVideoFrameSize dari kamera
                  .number_of_frame_buffers = 3,
                  .number_of_urbs = 3,
                  .urb_size = 10 * 1024,
                  .frame_heap_caps = MALLOC_CAP_SPIRAM,
              },
      };
      esp_err_t err = uvc_host_stream_open(&cfg, pdMS_TO_TICKS(2000), &stream);
      if (err == ESP_OK) {
        s_cam_mode = *m;
        s_skip = i;
        break;
      }
      stream = NULL;
      if (err == ESP_ERR_TIMEOUT && s_dev_connected_events == 0) {
        break; // belum ada kamera sama sekali, tidak perlu coba mode lain
      }
      ESP_LOGW(TAG, "Buka MJPEG %ux%u@%.0ffps gagal: %s", m->w, m->h, m->fps,
               esp_err_to_name(err));
    }

    if (!stream) {
      static int s_wait_count = 0;
      if (s_dev_connected_events == 0) {
        if (s_wait_count++ % 5 == 0) {
          ESP_LOGW(TAG, "Belum ada kamera UVC terdeteksi di port USB. Cek: kamera "
                        "dicolok ke port USB-A (USB 2.0 HS), dan board diberi daya cukup.");
        }
      } else {
        ESP_LOGE(TAG, "Kamera terdeteksi tapi tidak ada mode MJPEG yang bisa dibuka");
      }
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    fps_reset();
    s_frames_ok = s_frames_bad_size = s_frames_bad_soi = 0;
    esp_err_t start_err = uvc_host_stream_start(stream);
    if (start_err != ESP_OK) {
      ESP_LOGE(TAG, "Gagal memulai stream UVC: %s", esp_err_to_name(start_err));
      uvc_host_stream_close(stream);
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    s_cam_connected = true;
    ESP_LOGI(TAG, "Kamera USB UVC terhubung, MJPEG %ux%u@%.0ffps", s_cam_mode.w,
             s_cam_mode.h, s_cam_mode.fps);

    // Watchdog: stream terbuka tapi tidak ada frame sama sekali -> tutup,
    // lalu coba mode berikutnya.
    int64_t t0 = esp_timer_get_time();
    while (s_cam_connected &&
           (s_frames_ok + s_frames_bad_size + s_frames_bad_soi) == 0) {
      if (esp_timer_get_time() - t0 > NO_FRAME_WATCHDOG_MS * 1000LL) {
        ESP_LOGE(TAG, "Tidak ada frame dalam %d ms pada %ux%u. Stream ditutup, "
                      "coba mode berikutnya.",
                 NO_FRAME_WATCHDOG_MS, s_cam_mode.w, s_cam_mode.h);
        s_cam_connected = false;
        uvc_host_stream_stop(stream);
        uvc_host_stream_close(stream);
        s_skip++;
        vTaskDelay(pdMS_TO_TICKS(500));
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(200));
    }
  }
}

static bool init_usb_uvc(void) {
  s_uvc_mutex = xSemaphoreCreateMutex();
  s_uvc_frame_buf = heap_caps_malloc(UVC_FRAME_BUF_SIZE, MALLOC_CAP_SPIRAM);
  if (!s_uvc_mutex || !s_uvc_frame_buf) {
    ESP_LOGE(TAG, "Gagal alokasi buffer frame UVC di PSRAM");
    return false;
  }

  const usb_host_config_t host_config = {
      .skip_phy_setup = false,
      .intr_flags = ESP_INTR_FLAG_LOWMED,
  };
  esp_err_t err = usb_host_install(&host_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "usb_host_install gagal: %s", esp_err_to_name(err));
    return false;
  }
  xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL,
                          UVC_USB_HOST_PRIORITY, NULL, tskNO_AFFINITY);

  const uvc_host_driver_config_t uvc_driver_config = {
      .driver_task_stack_size = 4 * 1024,
      .driver_task_priority = UVC_USB_HOST_PRIORITY + 1,
      .xCoreID = tskNO_AFFINITY,
      .create_background_task = true,
      .event_cb = uvc_driver_event_cb,
      .user_ctx = NULL,
  };
  ESP_ERROR_CHECK(uvc_host_install(&uvc_driver_config));

  xTaskCreatePinnedToCore(uvc_manager_task, "uvc_mgr", 4096, NULL,
                          UVC_USB_HOST_PRIORITY - 2, NULL, tskNO_AFFINITY);
  ESP_LOGI(TAG, "USB Host UVC siap, menunggu kamera dicolok...");
  return true;
}

// ======================= WiFi Station =======================
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id,
                               void *data) {
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    ESP_LOGI(TAG, "WiFi: menyambung ke SSID \"%s\"...", WIFI_STA_SSID);
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    const wifi_event_sta_disconnected_t *ev = data;
    s_wifi_connected = false;
    ESP_LOGW(TAG, "WiFi: terputus (reason=%d), coba lagi dalam %d ms",
             ev->reason, WIFI_RETRY_DELAY_MS);
    vTaskDelay(pdMS_TO_TICKS(WIFI_RETRY_DELAY_MS));
    esp_wifi_connect();
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    const ip_event_got_ip_t *ev = data;
    snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
    s_wifi_connected = true;
    ESP_LOGI(TAG, "=================================================");
    ESP_LOGI(TAG, "  WiFi tersambung ke: [ %s ]", WIFI_STA_SSID);
    ESP_LOGI(TAG, "  IP ESP32-P4      : %s", s_ip_str);
    ESP_LOGI(TAG, "  Buka di browser  : http://%s", s_ip_str);
    ESP_LOGI(TAG, "  Stream langsung  : http://%s:81/stream", s_ip_str);
    ESP_LOGI(TAG, "=================================================");
  }
}

// Cetak ulang IP berkala, berguna jika serial monitor dibuka belakangan
static void ip_report_task(void *arg) {
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(10000));
    if (s_wifi_connected) {
      ESP_LOGI(TAG, "IP: http://%s | kamera: %s | client stream: %d", s_ip_str,
               s_cam_connected ? "terhubung" : "belum dicolok",
               s_stream_clients);
      if (s_cam_connected) {
        ESP_LOGI(TAG, "Frame: ok=%lu, ditolak(ukuran)=%lu, ditolak(bukan JPEG)=%lu, "
                      "FPS kamera=%.1f, FPS stream=%.1f",
                 (unsigned long)s_frames_ok, (unsigned long)s_frames_bad_size,
                 (unsigned long)s_frames_bad_soi, s_cam_fps, s_stream_fps);
      }
    } else {
      ESP_LOGW(TAG, "WiFi belum tersambung ke \"%s\"", WIFI_STA_SSID);
    }
  }
}

static void init_wifi_sta(void) {
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                             wifi_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             wifi_event_handler, NULL));

  wifi_config_t wifi_config = {
      .sta =
          {
              .ssid = WIFI_STA_SSID,
              .password = WIFI_STA_PASS,
              .threshold.authmode =
                  WIFI_AUTH_OPEN, // terima WPA/WPA2/WPA3 maupun open
          },
  };

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());

  // Matikan power save: mode default (modem sleep) menahan paket sampai
  // beacon berikutnya sehingga stream video patah-patah.
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

  xTaskCreate(ip_report_task, "ip_report", 3072, NULL, 3, NULL);
}

void app_main(void) {
  ESP_LOGI(TAG, "Memulai Test USB Camera Web Streaming...");

  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }

  // 1. USB Host + driver UVC
  if (!init_usb_uvc()) {
    return;
  }

  // 2. WiFi Station & Web Server
  init_wifi_sta();
  start_webserver();
}
