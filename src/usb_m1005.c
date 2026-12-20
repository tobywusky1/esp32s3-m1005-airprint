#include "usb_m1005.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_m1005";

#define USB_CLASS_PRINTER           0x07
#define PRN_REQ_GET_DEVICE_ID       0x00
#define PRN_REQ_GET_PORT_STATUS     0x01

#define OUT_XFER_SIZE               4096
#define OUT_XFER_COUNT              2
#define CTRL_XFER_SIZE              (sizeof(usb_setup_packet_t) + 512)
#define CTRL_TIMEOUT_MS             4000
#define STALL_NO_REASON_LIMIT_MS    90000
#define PAPER_OUT_WAIT_LIMIT_MS     600000  /* Wait up to 10 minutes for user to reload paper */

static struct {
    usb_host_client_handle_t client;
    TaskHandle_t client_task;
    usb_m1005_event_cb_t event_cb;

    SemaphoreHandle_t lock;
    SemaphoreHandle_t ctrl_mutex;
    SemaphoreHandle_t ctrl_sem;

    uint8_t pending_addr;
    volatile bool has_pending;
    volatile bool dev_gone;
    volatile bool reset_requested;
    bool teardown;

    usb_device_handle_t dev;
    uint8_t intf;
    uint8_t alt;
    uint8_t ep_out;
    uint8_t ep_in;
    bool claimed;
    volatile bool connected;

    usb_transfer_t *out_xfers[OUT_XFER_COUNT];
    usb_transfer_t *ctrl_xfer;
    QueueHandle_t out_free_q;
    usb_transfer_t *fill_xfer;
    atomic_int out_inflight;

    volatile bool ctrl_done;
    volatile bool ctrl_inflight;

    volatile bool job_active;
    volatile bool abort_flag;
    volatile usb_transfer_status_t out_err_status;
    volatile TickType_t last_progress_tick;

    usb_m1005_status_t status;
} s_usb;

static void str_desc_to_ascii(const usb_str_desc_t *d, char *out, size_t max_len)
{
    size_t j = 0;
    if (d && d->bLength >= 2) {
        size_t chars = (size_t)(d->bLength - 2) / 2;
        for (size_t i = 0; i < chars && j < max_len - 1; i++) {
            uint16_t ch = d->wData[i];
            out[j++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
        }
    }
    out[j] = '\0';
}

static void decode_port_status_bits(uint8_t port, usb_m1005_status_t *st)
{
    st->port_status = port;
    st->paper_empty = (port & 0x20) != 0;
    st->online      = (port & 0x10) != 0;
    st->has_error   = (port & 0x08) == 0;
}

static void out_xfer_cb(usb_transfer_t *xfer)
{
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        s_usb.last_progress_tick = xTaskGetTickCount();
        xSemaphoreTake(s_usb.lock, portMAX_DELAY);
        s_usb.status.total_bytes_sent += (uint64_t)xfer->actual_num_bytes;
        xSemaphoreGive(s_usb.lock);
    } else if (xfer->status != USB_TRANSFER_STATUS_CANCELED) {
        if (s_usb.out_err_status == USB_TRANSFER_STATUS_COMPLETED) {
            s_usb.out_err_status = xfer->status;
            ESP_LOGW(TAG, "Bulk OUT transfer failed: status=%d", xfer->status);
        }
    }
    atomic_fetch_sub(&s_usb.out_inflight, 1);
    xQueueSend(s_usb.out_free_q, &xfer, 0);
}

static void ctrl_xfer_cb(usb_transfer_t *xfer)
{
    (void)xfer;
    s_usb.ctrl_done = true;
    s_usb.ctrl_inflight = false;
    xSemaphoreGive(s_usb.ctrl_sem);
}

static esp_err_t ctrl_transfer(uint8_t bmRequestType, uint8_t bRequest,
                               uint16_t wValue, uint16_t wIndex,
                               uint16_t wLength, uint8_t *data, size_t *actual)
{
    if (!s_usb.dev || s_usb.dev_gone || !s_usb.ctrl_xfer) {
        return ESP_ERR_INVALID_STATE;
    }
    if (wLength > CTRL_XFER_SIZE - sizeof(usb_setup_packet_t)) {
        return ESP_ERR_INVALID_SIZE;
    }

    xSemaphoreTake(s_usb.ctrl_mutex, portMAX_DELAY);
    if (!s_usb.dev || s_usb.dev_gone || !s_usb.ctrl_xfer || s_usb.ctrl_inflight) {
        xSemaphoreGive(s_usb.ctrl_mutex);
        return s_usb.ctrl_inflight ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
    }

    usb_setup_packet_t *setup = (usb_setup_packet_t *)s_usb.ctrl_xfer->data_buffer;
    setup->bmRequestType = bmRequestType;
    setup->bRequest = bRequest;
    setup->wValue = wValue;
    setup->wIndex = wIndex;
    setup->wLength = wLength;

    if (!(bmRequestType & USB_BM_REQUEST_TYPE_DIR_IN) && wLength && data) {
        memcpy(s_usb.ctrl_xfer->data_buffer + sizeof(usb_setup_packet_t), data, wLength);
    }

    s_usb.ctrl_xfer->num_bytes = sizeof(usb_setup_packet_t) + wLength;
    s_usb.ctrl_xfer->device_handle = s_usb.dev;
    s_usb.ctrl_xfer->bEndpointAddress = 0;
    s_usb.ctrl_done = false;
    xSemaphoreTake(s_usb.ctrl_sem, 0);

    s_usb.ctrl_inflight = true;
    esp_err_t err = usb_host_transfer_submit_control(s_usb.client, s_usb.ctrl_xfer);
    if (err != ESP_OK) {
        s_usb.ctrl_inflight = false;
    } else {
        bool in_client = (xTaskGetCurrentTaskHandle() == s_usb.client_task);
        TickType_t start = xTaskGetTickCount();
        while (!s_usb.ctrl_done && (xTaskGetTickCount() - start) < pdMS_TO_TICKS(CTRL_TIMEOUT_MS)) {
            if (in_client) {
                usb_host_client_handle_events(s_usb.client, pdMS_TO_TICKS(10));
            } else {
                xSemaphoreTake(s_usb.ctrl_sem, pdMS_TO_TICKS(50));
            }
        }
        if (!s_usb.ctrl_done) {
            err = ESP_ERR_TIMEOUT;
        } else if (s_usb.ctrl_xfer->status == USB_TRANSFER_STATUS_STALL) {
            err = ESP_ERR_NOT_SUPPORTED;
        } else if (s_usb.ctrl_xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
            err = ESP_FAIL;
        }
    }

    if (err == ESP_OK && (bmRequestType & USB_BM_REQUEST_TYPE_DIR_IN) && data) {
        size_t n = s_usb.ctrl_xfer->actual_num_bytes - sizeof(usb_setup_packet_t);
        if (n > wLength) n = wLength;
        memcpy(data, s_usb.ctrl_xfer->data_buffer + sizeof(usb_setup_packet_t), n);
        if (actual) *actual = n;
    }

    xSemaphoreGive(s_usb.ctrl_mutex);
    return err;
}

static esp_err_t read_port_status_ep0(uint8_t *out_status)
{
    uint8_t req = USB_BM_REQUEST_TYPE_DIR_IN |
                  USB_BM_REQUEST_TYPE_TYPE_CLASS |
                  USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    size_t got = 0;
    uint8_t val = 0;
    esp_err_t err = ctrl_transfer(req, PRN_REQ_GET_PORT_STATUS, 0, s_usb.intf, 1, &val, &got);
    if (err == ESP_OK && got == 1) {
        *out_status = val;
        xSemaphoreTake(s_usb.lock, portMAX_DELAY);
        decode_port_status_bits(val, &s_usb.status);
        xSemaphoreGive(s_usb.lock);
        return ESP_OK;
    }
    return err == ESP_OK ? ESP_FAIL : err;
}

static void abort_out_pipe(void)
{
    if (s_usb.dev && s_usb.ep_out) {
        usb_host_endpoint_halt(s_usb.dev, s_usb.ep_out);
        usb_host_endpoint_flush(s_usb.dev, s_usb.ep_out);
        usb_host_endpoint_clear(s_usb.dev, s_usb.ep_out);
    }
}

/* Locate Printer Class (07/01/xx) interface in composite descriptor (Interface 1 on M1005) */
static bool find_printer_class_interface(const usb_config_desc_t *cfg)
{
    int offset = 0;
    int best_rank = -1;
    uint8_t cur_intf = 0, cur_alt = 0, cur_out = 0, cur_in = 0;
    int cur_proto = 0;
    bool in_prn = false;

    const usb_standard_desc_t *d = (const usb_standard_desc_t *)cfg;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != NULL) {
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            int rank = (cur_proto == 2) ? 3 : (cur_proto == 1) ? 2 : (cur_proto == 3) ? 1 : 0;
            if (in_prn && cur_out && rank > best_rank) {
                best_rank = rank;
                s_usb.intf = cur_intf;
                s_usb.alt = cur_alt;
                s_usb.ep_out = cur_out;
                s_usb.ep_in = cur_in;
            }
            const usb_intf_desc_t *id = (const usb_intf_desc_t *)d;
            ESP_LOGI(TAG, "  USB Interface %u alt %u: class=%02x/%02x/%02x endpoints=%u",
                     id->bInterfaceNumber, id->bAlternateSetting,
                     id->bInterfaceClass, id->bInterfaceSubClass, id->bInterfaceProtocol,
                     id->bNumEndpoints);
            in_prn = (id->bInterfaceClass == USB_CLASS_PRINTER && id->bInterfaceSubClass == 0x01);
            cur_intf = id->bInterfaceNumber;
            cur_alt = id->bAlternateSetting;
            cur_proto = id->bInterfaceProtocol;
            cur_out = cur_in = 0;
        } else if (in_prn && d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)d;
            if ((ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK) == USB_BM_ATTRIBUTES_XFER_BULK) {
                if (ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
                    cur_in = ep->bEndpointAddress;
                } else {
                    cur_out = ep->bEndpointAddress;
                }
            }
        }
    }

    int rank = (cur_proto == 2) ? 3 : (cur_proto == 1) ? 2 : (cur_proto == 3) ? 1 : 0;
    if (in_prn && cur_out && rank > best_rank) {
        best_rank = rank;
        s_usb.intf = cur_intf;
        s_usb.alt = cur_alt;
        s_usb.ep_out = cur_out;
        s_usb.ep_in = cur_in;
    }
    return best_rank >= 0;
}

static void release_usb_resources(void)
{
    if (s_usb.claimed && s_usb.dev) {
        usb_host_interface_release(s_usb.client, s_usb.dev, s_usb.intf);
    }
    s_usb.claimed = false;

    for (int i = 0; i < OUT_XFER_COUNT; i++) {
        if (s_usb.out_xfers[i]) {
            usb_host_transfer_free(s_usb.out_xfers[i]);
            s_usb.out_xfers[i] = NULL;
        }
    }
    if (s_usb.ctrl_xfer) {
        usb_host_transfer_free(s_usb.ctrl_xfer);
        s_usb.ctrl_xfer = NULL;
    }
    xQueueReset(s_usb.out_free_q);

    if (s_usb.dev) {
        usb_host_device_close(s_usb.client, s_usb.dev);
        s_usb.dev = NULL;
    }
    s_usb.ep_out = s_usb.ep_in = 0;
}

static void attach_device(uint8_t addr)
{
    ESP_LOGI(TAG, "Opening USB device at address %u...", addr);
    if (usb_host_device_open(s_usb.client, addr, &s_usb.dev) != ESP_OK) {
        s_usb.dev = NULL;
        return;
    }

    const usb_device_desc_t *dd = NULL;
    const usb_config_desc_t *cfg = NULL;
    usb_device_info_t di;
    usb_host_get_device_descriptor(s_usb.dev, &dd);
    usb_host_get_active_config_descriptor(s_usb.dev, &cfg);
    usb_host_device_info(s_usb.dev, &di);

    char mfg[48] = "", prod[48] = "", ser[32] = "";
    str_desc_to_ascii(di.str_desc_manufacturer, mfg, sizeof(mfg));
    str_desc_to_ascii(di.str_desc_product, prod, sizeof(prod));
    str_desc_to_ascii(di.str_desc_serial_num, ser, sizeof(ser));

    ESP_LOGI(TAG, "USB Device %04x:%04x '%s' '%s' (SN: '%s')",
             dd->idVendor, dd->idProduct, mfg, prod, ser);

    if (!find_printer_class_interface(cfg)) {
        ESP_LOGW(TAG, "Device %04x:%04x has no USB Printer Class Bulk OUT interface; ignoring",
                 dd->idVendor, dd->idProduct);
        usb_host_device_close(s_usb.client, s_usb.dev);
        s_usb.dev = NULL;
        return;
    }

    ESP_LOGI(TAG, "Claiming Printer Interface %u (alt %u), Bulk OUT=0x%02x, Bulk IN=0x%02x",
             s_usb.intf, s_usb.alt, s_usb.ep_out, s_usb.ep_in);

    esp_err_t err = usb_host_transfer_alloc(CTRL_XFER_SIZE, 0, &s_usb.ctrl_xfer);
    for (int i = 0; i < OUT_XFER_COUNT && err == ESP_OK; i++) {
        err = usb_host_transfer_alloc(OUT_XFER_SIZE, 0, &s_usb.out_xfers[i]);
    }
    if (err == ESP_OK) {
        err = usb_host_interface_claim(s_usb.client, s_usb.dev, s_usb.intf, s_usb.alt);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to claim printer interface: %s", esp_err_to_name(err));
        release_usb_resources();
        return;
    }

    s_usb.claimed = true;
    s_usb.ctrl_xfer->callback = ctrl_xfer_cb;
    s_usb.ctrl_xfer->context = NULL;

    for (int i = 0; i < OUT_XFER_COUNT; i++) {
        s_usb.out_xfers[i]->device_handle = s_usb.dev;
        s_usb.out_xfers[i]->bEndpointAddress = s_usb.ep_out;
        s_usb.out_xfers[i]->callback = out_xfer_cb;
        s_usb.out_xfers[i]->context = NULL;
        xQueueSend(s_usb.out_free_q, &s_usb.out_xfers[i], 0);
    }

    if (s_usb.alt != 0) {
        uint8_t sreq = USB_BM_REQUEST_TYPE_DIR_OUT |
                       USB_BM_REQUEST_TYPE_TYPE_STANDARD |
                       USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
        ctrl_transfer(sreq, USB_B_REQUEST_SET_INTERFACE, s_usb.alt, s_usb.intf, 0, NULL, NULL);
    }

    /* Query IEEE 1284 Device ID */
    char ieee_id[192] = "";
    uint8_t id_buf[512];
    size_t got = 0;
    uint8_t req = USB_BM_REQUEST_TYPE_DIR_IN |
                  USB_BM_REQUEST_TYPE_TYPE_CLASS |
                  USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    if (ctrl_transfer(req, PRN_REQ_GET_DEVICE_ID, cfg->bConfigurationValue - 1,
                      (uint16_t)((s_usb.intf << 8) | s_usb.alt),
                      sizeof(id_buf) - 1, id_buf, &got) == ESP_OK && got > 2) {
        size_t id_len = ((size_t)id_buf[0] << 8) | id_buf[1];
        if (id_len < 2 || id_len > got) id_len = got;
        id_len -= 2;
        if (id_len >= sizeof(ieee_id)) id_len = sizeof(ieee_id) - 1;
        memcpy(ieee_id, id_buf + 2, id_len);
        ieee_id[id_len] = '\0';
        ESP_LOGI(TAG, "IEEE 1284 ID: %s", ieee_id);
    }

    bool is_m1005 = (dd->idVendor == HP_USB_VID && dd->idProduct == HP_M1005_USB_PID) ||
                    (strstr(ieee_id, "M1005") != NULL) ||
                    (strstr(prod, "M1005") != NULL);

    xSemaphoreTake(s_usb.lock, portMAX_DELAY);
    uint64_t prev_bytes = s_usb.status.total_bytes_sent;
    memset(&s_usb.status, 0, sizeof(s_usb.status));
    s_usb.status.connected = true;
    s_usb.status.is_m1005 = is_m1005;
    s_usb.status.vid = dd->idVendor;
    s_usb.status.pid = dd->idProduct;
    s_usb.status.interface_num = s_usb.intf;
    s_usb.status.ep_out = s_usb.ep_out;
    s_usb.status.ep_in = s_usb.ep_in;
    s_usb.status.port_status = 0x18;
    s_usb.status.online = true;
    s_usb.status.total_bytes_sent = prev_bytes;
    snprintf(s_usb.status.manufacturer, sizeof(s_usb.status.manufacturer), "%s", mfg[0] ? mfg : "Hewlett-Packard");
    snprintf(s_usb.status.product, sizeof(s_usb.status.product), "%s", prod[0] ? prod : "HP LaserJet M1005");
    snprintf(s_usb.status.serial, sizeof(s_usb.status.serial), "%s", ser);
    snprintf(s_usb.status.ieee1284_id, sizeof(s_usb.status.ieee1284_id), "%s", ieee_id);
    xSemaphoreGive(s_usb.lock);

    s_usb.dev_gone = false;
    s_usb.teardown = false;
    s_usb.connected = true;

    uint8_t port = 0;
    if (read_port_status_ep0(&port) == ESP_OK) {
        ESP_LOGI(TAG, "Printer ready! Port status=0x%02x (online=%d, paper_empty=%d, err=%d)",
                 port, (port & 0x10) != 0, (port & 0x20) != 0, (port & 0x08) == 0);
    }

    if (s_usb.event_cb) {
        s_usb.event_cb(true);
    }
}

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        s_usb.pending_addr = msg->new_dev.address;
        s_usb.has_pending = true;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        if (s_usb.dev && msg->dev_gone.dev_hdl == s_usb.dev) {
            s_usb.dev_gone = true;
        }
    }
}

static void usb_client_task(void *arg)
{
    (void)arg;
    for (;;) {
        usb_host_client_handle_events(s_usb.client, pdMS_TO_TICKS(50));

        if (s_usb.has_pending && !s_usb.dev && !s_usb.teardown && !s_usb.dev_gone) {
            uint8_t addr = s_usb.pending_addr;
            s_usb.has_pending = false;
            attach_device(addr);
        }

        if (s_usb.dev_gone && !s_usb.teardown) {
            ESP_LOGW(TAG, "USB printer disconnected");
            s_usb.teardown = true;
            s_usb.connected = false;
            s_usb.abort_flag = true;
            xSemaphoreTake(s_usb.lock, portMAX_DELAY);
            s_usb.status.connected = false;
            xSemaphoreGive(s_usb.lock);
            if (s_usb.event_cb) {
                s_usb.event_cb(false);
            }
        }

        if (s_usb.teardown && !s_usb.job_active) {
            if (atomic_load(&s_usb.out_inflight) > 0) {
                abort_out_pipe();
            }
            if (atomic_load(&s_usb.out_inflight) == 0 && !s_usb.ctrl_inflight &&
                xSemaphoreTake(s_usb.ctrl_mutex, 0) == pdTRUE) {
                release_usb_resources();
                xSemaphoreGive(s_usb.ctrl_mutex);
                s_usb.dev_gone = false;
                s_usb.abort_flag = false;
                s_usb.teardown = false;
                ESP_LOGI(TAG, "USB device teardown complete");
            }
        }

        /* Execute hardware root port bus reset (SE0) once active job has released the device */
        if (s_usb.reset_requested && !s_usb.job_active) {
            s_usb.reset_requested = false;
            ESP_LOGW(TAG, "Performing USB Root Port hardware bus reset for M1005 clean recovery...");
            usb_host_lib_set_root_port_power(false);
            /* Pump client events while device disconnects */
            for (int i = 0; i < 12; i++) {
                usb_host_client_handle_events(s_usb.client, pdMS_TO_TICKS(30));
                if (s_usb.dev_gone && !s_usb.teardown) {
                    s_usb.teardown = true;
                    s_usb.connected = false;
                    xSemaphoreTake(s_usb.lock, portMAX_DELAY);
                    s_usb.status.connected = false;
                    xSemaphoreGive(s_usb.lock);
                }
                if (s_usb.teardown && atomic_load(&s_usb.out_inflight) == 0 && !s_usb.ctrl_inflight) {
                    if (xSemaphoreTake(s_usb.ctrl_mutex, 0) == pdTRUE) {
                        release_usb_resources();
                        xSemaphoreGive(s_usb.ctrl_mutex);
                        s_usb.dev_gone = false;
                        s_usb.teardown = false;
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(250));
            usb_host_lib_set_root_port_power(true);
            ESP_LOGI(TAG, "USB Root Port power restored; awaiting M1005 re-enumeration");
        }
    }
}

static void usb_lib_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

esp_err_t usb_m1005_init(usb_m1005_event_cb_t on_conn_change)
{
    memset(&s_usb, 0, sizeof(s_usb));
    s_usb.event_cb = on_conn_change;
    s_usb.lock = xSemaphoreCreateMutex();
    s_usb.ctrl_mutex = xSemaphoreCreateMutex();
    s_usb.ctrl_sem = xSemaphoreCreateBinary();
    s_usb.out_free_q = xQueueCreate(OUT_XFER_COUNT, sizeof(usb_transfer_t *));
    if (!s_usb.lock || !s_usb.ctrl_mutex || !s_usb.ctrl_sem || !s_usb.out_free_q) {
        return ESP_ERR_NO_MEM;
    }

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install failed");

    if (xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 6, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    const usb_host_client_config_t client_cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 12,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    ESP_RETURN_ON_ERROR(usb_host_client_register(&client_cfg, &s_usb.client), TAG, "usb_host_client_register failed");

    if (xTaskCreatePinnedToCore(usb_client_task, "usb_client", 6144, NULL, 5, &s_usb.client_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "USB OTG Host initialized on GPIO19(D-)/GPIO20(D+), waiting for HP LaserJet M1005...");
    return ESP_OK;
}

bool usb_m1005_is_connected(void)
{
    return s_usb.connected && !s_usb.dev_gone;
}

void usb_m1005_get_status(usb_m1005_status_t *out, bool poll_ep0)
{
    if (!out) {
        return;
    }
    if (poll_ep0 && usb_m1005_is_connected() && !s_usb.job_active) {
        uint8_t port = 0;
        read_port_status_ep0(&port);
    }
    xSemaphoreTake(s_usb.lock, portMAX_DELAY);
    *out = s_usb.status;
    out->connected = usb_m1005_is_connected();
    xSemaphoreGive(s_usb.lock);
}

esp_err_t usb_m1005_job_begin(void)
{
    if (!usb_m1005_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_usb.lock, portMAX_DELAY);
    if (s_usb.job_active) {
        xSemaphoreGive(s_usb.lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_usb.job_active = true;
    xSemaphoreGive(s_usb.lock);

    for (int i = 0; i < 100 && uxQueueMessagesWaiting(s_usb.out_free_q) < OUT_XFER_COUNT; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (uxQueueMessagesWaiting(s_usb.out_free_q) < OUT_XFER_COUNT) {
        s_usb.job_active = false;
        return ESP_ERR_TIMEOUT;
    }

    s_usb.abort_flag = false;
    s_usb.out_err_status = USB_TRANSFER_STATUS_COMPLETED;
    s_usb.last_progress_tick = xTaskGetTickCount();
    s_usb.fill_xfer = NULL;
    return ESP_OK;
}

static esp_err_t check_active_link(void)
{
    if (!usb_m1005_is_connected()) return ESP_ERR_INVALID_STATE;
    if (s_usb.abort_flag) return ESP_ERR_INVALID_STATE;
    if (s_usb.out_err_status != USB_TRANSFER_STATUS_COMPLETED) return ESP_FAIL;
    return ESP_OK;
}

static esp_err_t wait_for_free_out_xfer(void)
{
    TickType_t wait_start = xTaskGetTickCount();
    TickType_t last_check = wait_start;

    while (!s_usb.fill_xfer) {
        ESP_RETURN_ON_ERROR(check_active_link(), TAG, "USB link aborted");
        if (xQueueReceive(s_usb.out_free_q, &s_usb.fill_xfer, pdMS_TO_TICKS(200)) == pdTRUE) {
            s_usb.fill_xfer->num_bytes = 0;
            return ESP_OK;
        }

        TickType_t now = xTaskGetTickCount();
        if ((now - last_check) >= pdMS_TO_TICKS(5000)) {
            last_check = now;
            uint8_t port = 0;
            bool paper_or_err = false;
            if (read_port_status_ep0(&port) == ESP_OK) {
                paper_or_err = ((port & 0x20) != 0) || ((port & 0x08) == 0);
                ESP_LOGW(TAG, "Printer NAKing data (%lus), port=0x%02x%s",
                         (unsigned long)((now - wait_start) / configTICK_RATE_HZ),
                         port,
                         (port & 0x20) ? " [PAPER EMPTY - load paper to resume]" : "");
            }
            uint32_t limit_ms = paper_or_err ? PAPER_OUT_WAIT_LIMIT_MS : STALL_NO_REASON_LIMIT_MS;
            if ((now - s_usb.last_progress_tick) > pdMS_TO_TICKS(limit_ms)) {
                ESP_LOGE(TAG, "USB Bulk OUT stalled beyond timeout (%u ms), aborting job", (unsigned)limit_ms);
                return ESP_ERR_TIMEOUT;
            }
        }
    }
    return ESP_OK;
}

static esp_err_t submit_current_fill(void)
{
    usb_transfer_t *x = s_usb.fill_xfer;
    s_usb.fill_xfer = NULL;
    if (!x) return ESP_OK;
    if (x->num_bytes == 0) {
        xQueueSend(s_usb.out_free_q, &x, 0);
        return ESP_OK;
    }
    atomic_fetch_add(&s_usb.out_inflight, 1);
    esp_err_t err = usb_host_transfer_submit(x);
    if (err != ESP_OK) {
        atomic_fetch_sub(&s_usb.out_inflight, 1);
        xQueueSend(s_usb.out_free_q, &x, 0);
    }
    return err;
}

esp_err_t usb_m1005_write(const uint8_t *data, size_t len)
{
    if (!s_usb.job_active) {
        return ESP_ERR_INVALID_STATE;
    }
    while (len > 0) {
        ESP_RETURN_ON_ERROR(wait_for_free_out_xfer(), TAG, "wait buffer failed");
        size_t space = OUT_XFER_SIZE - (size_t)s_usb.fill_xfer->num_bytes;
        size_t take = len < space ? len : space;
        memcpy(s_usb.fill_xfer->data_buffer + s_usb.fill_xfer->num_bytes, data, take);
        s_usb.fill_xfer->num_bytes += (int)take;
        data += take;
        len -= take;

        if (s_usb.fill_xfer->num_bytes == OUT_XFER_SIZE) {
            ESP_RETURN_ON_ERROR(submit_current_fill(), TAG, "submit failed");
        }
    }
    return ESP_OK;
}

esp_err_t usb_m1005_flush(void)
{
    if (!s_usb.job_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_usb.fill_xfer) {
        ESP_RETURN_ON_ERROR(submit_current_fill(), TAG, "flush submit failed");
    }

    TickType_t wait_start = xTaskGetTickCount();
    TickType_t last_check = wait_start;
    while (uxQueueMessagesWaiting(s_usb.out_free_q) < OUT_XFER_COUNT) {
        ESP_RETURN_ON_ERROR(check_active_link(), TAG, "flush aborted");
        vTaskDelay(pdMS_TO_TICKS(15));
        TickType_t now = xTaskGetTickCount();
        if ((now - last_check) >= pdMS_TO_TICKS(5000)) {
            last_check = now;
            uint8_t port = 0;
            bool paper_or_err = false;
            if (read_port_status_ep0(&port) == ESP_OK) {
                paper_or_err = ((port & 0x20) != 0) || ((port & 0x08) == 0);
            }
            uint32_t limit_ms = paper_or_err ? PAPER_OUT_WAIT_LIMIT_MS : STALL_NO_REASON_LIMIT_MS;
            if ((now - s_usb.last_progress_tick) > pdMS_TO_TICKS(limit_ms)) {
                return ESP_ERR_TIMEOUT;
            }
        }
    }
    return check_active_link();
}

void usb_m1005_abort_active(void)
{
    if (s_usb.job_active) {
        ESP_LOGW(TAG, "Aborting active USB job transfer");
        s_usb.abort_flag = true;
    }
}

esp_err_t usb_m1005_job_end(bool need_bus_reset)
{
    if (!s_usb.job_active) {
        return ESP_OK;
    }

    esp_err_t err = ESP_OK;
    if (!need_bus_reset && check_active_link() == ESP_OK) {
        err = usb_m1005_flush();
        if (err != ESP_OK) {
            need_bus_reset = true;
        }
    }

    if (s_usb.fill_xfer) {
        usb_transfer_t *x = s_usb.fill_xfer;
        s_usb.fill_xfer = NULL;
        xQueueSend(s_usb.out_free_q, &x, 0);
    }

    if (atomic_load(&s_usb.out_inflight) > 0 && !s_usb.dev_gone) {
        abort_out_pipe();
        for (int i = 0; i < 50 && atomic_load(&s_usb.out_inflight) > 0; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    if (need_bus_reset && !s_usb.dev_gone && s_usb.connected) {
        s_usb.reset_requested = true;
    }

    s_usb.job_active = false;
    return err;
}

esp_err_t usb_m1005_bus_reset(void)
{
    if (s_usb.job_active) {
        s_usb.abort_flag = true;
    }
    s_usb.reset_requested = true;
    return ESP_OK;
}
