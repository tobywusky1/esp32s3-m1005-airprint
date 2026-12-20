#include "raw9100.h"
#include "print_pipeline.h"
#include "usb_m1005.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "raw9100";

#define RAW_RECV_BUF_SIZE   16384
#define RAW_IDLE_TIMEOUT_S  45

static void raw9100_task(void *arg)
{
    (void)arg;
    uint8_t *rx_buf = (uint8_t *)heap_caps_malloc(RAW_RECV_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rx_buf) {
        rx_buf = (uint8_t *)malloc(4096);
    }
    size_t buf_cap = rx_buf ? RAW_RECV_BUF_SIZE : 0;
    if (!rx_buf) {
        ESP_LOGE(TAG, "Failed to allocate RAW9100 buffer");
        vTaskDelete(NULL);
        return;
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        free(rx_buf);
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(RAW9100_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_fd, 2) != 0) {
        ESP_LOGE(TAG, "bind/listen on TCP %d failed: errno=%d", RAW9100_PORT, errno);
        close(listen_fd);
        free(rx_buf);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "TCP %d RAW (JetDirect) print server listening for Windows PCs", RAW9100_PORT);

    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int fd = accept(listen_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (!usb_m1005_is_connected()) {
            ESP_LOGW(TAG, "Rejecting TCP 9100 connection: USB printer not connected");
            close(fd);
            continue;
        }

        /* Acquire global pipeline lock (wait up to 15s if another job is finishing) */
        if (!print_pipeline_begin_external_job("Windows RAW:9100", 15000)) {
            ESP_LOGW(TAG, "Rejecting TCP 9100 connection: printer busy");
            close(fd);
            continue;
        }

        struct timeval tv = { .tv_sec = RAW_IDLE_TIMEOUT_S, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

        esp_err_t uerr = usb_m1005_job_begin();
        if (uerr != ESP_OK) {
            print_pipeline_end_external_job(false);
            close(fd);
            continue;
        }

        size_t total = 0;
        bool clean_eof = false;
        bool had_error = false;
        ESP_LOGI(TAG, "Accepted Windows RAW:9100 print stream");

        for (;;) {
            if (print_pipeline_is_cancel_requested()) {
                ESP_LOGW(TAG, "RAW:9100 job cancelled by user");
                had_error = true;
                break;
            }
            ssize_t n = recv(fd, rx_buf, buf_cap, 0);
            if (n == 0) {
                clean_eof = true;
                break;
            }
            if (n < 0) {
                ESP_LOGW(TAG, "RAW:9100 socket closed/timed out after %u bytes (errno=%d)", (unsigned)total, errno);
                had_error = (total > 0);
                break;
            }
            total += (size_t)n;
            print_pipeline_update_external_bytes(total);
            if (usb_m1005_write(rx_buf, (size_t)n) != ESP_OK) {
                had_error = true;
                break;
            }
        }

        /* Only reset USB bus if bytes were partially sent and cut off abnormally */
        bool need_reset = had_error && (total > 0) && !clean_eof;
        if (usb_m1005_job_end(need_reset) != ESP_OK) {
            had_error = true;
        }
        close(fd);
        print_pipeline_end_external_job(!had_error);
        ESP_LOGI(TAG, "RAW:9100 stream finished: %u bytes (%s)",
                 (unsigned)total, had_error ? "aborted/reset" : "ok");
    }
}

esp_err_t raw9100_start(void)
{
    if (xTaskCreatePinnedToCore(raw9100_task, "raw9100", 4096, NULL, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
