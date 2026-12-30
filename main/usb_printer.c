#include "usb_printer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hbp_encoder.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

#define TAG "usb_printer"

#define USB_CLASS_PRINTER              0x07
#define USB_SUBCLASS_PRINTER           0x01
#define USB_PRINTER_REQ_GET_DEVICE_ID  0x00
#define USB_BULK_OUT_BUFFER_SIZE       8192
#define USB_BULK_IN_BUFFER_SIZE        4096
#define USB_CTRL_TIMEOUT_MS            2000
#define USB_CLIENT_EVENT_MSG_MAX       8

typedef struct {
    usb_host_client_handle_t client_hdl;
    usb_device_handle_t dev_hdl;
    uint8_t dev_addr;
    usb_transfer_t *out_xfer;
    usb_transfer_t *in_xfer;
    usb_transfer_t *ctrl_xfer;
    SemaphoreHandle_t state_mutex;
    SemaphoreHandle_t io_mutex;
    SemaphoreHandle_t out_done_sem;
    SemaphoreHandle_t in_done_sem;
    SemaphoreHandle_t ctrl_done_sem;
    usb_printer_info_t info;
    usb_printer_state_cb_t state_cb;
    volatile bool out_in_flight;
    volatile bool in_in_flight;
    volatile bool ctrl_in_flight;
    volatile bool disconnecting;
} usb_printer_ctx_t;

static usb_printer_ctx_t s_ctx;

static void notify_state_change(void)
{
    if (!s_ctx.state_cb) {
        return;
    }
    usb_printer_info_t snapshot;
    usb_printer_get_info(&snapshot);
    s_ctx.state_cb(&snapshot);
}

static void copy_trimmed(char *dst, size_t dst_size, const char *src, size_t src_len)
{
    if (dst_size == 0) {
        return;
    }
    while (src_len > 0 && (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n')) {
        src++;
        src_len--;
    }
    while (src_len > 0 && (src[src_len - 1] == ' ' || src[src_len - 1] == '\t' ||
                           src[src_len - 1] == '\r' || src[src_len - 1] == '\n')) {
        src_len--;
    }
    if (src_len >= dst_size) {
        src_len = dst_size - 1;
    }
    memcpy(dst, src, src_len);
    dst[src_len] = '\0';
}

static void parse_ieee1284_id(const char *id_str, usb_printer_info_t *info)
{
    copy_trimmed(info->raw_device_id, sizeof(info->raw_device_id), id_str, strlen(id_str));

    const char *cursor = id_str;
    while (*cursor) {
        const char *semi = strchr(cursor, ';');
        size_t part_len = semi ? (size_t)(semi - cursor) : strlen(cursor);
        const char *colon = memchr(cursor, ':', part_len);
        if (colon) {
            size_t key_len = (size_t)(colon - cursor);
            const char *val = colon + 1;
            size_t val_len = part_len - key_len - 1;

            char key[32];
            copy_trimmed(key, sizeof(key), cursor, key_len);

            if (strcasecmp(key, "MFG") == 0 || strcasecmp(key, "MANUFACTURER") == 0) {
                copy_trimmed(info->manufacturer, sizeof(info->manufacturer), val, val_len);
            } else if (strcasecmp(key, "MDL") == 0 || strcasecmp(key, "MODEL") == 0) {
                copy_trimmed(info->model, sizeof(info->model), val, val_len);
            } else if (strcasecmp(key, "CMD") == 0 || strcasecmp(key, "COMMAND SET") == 0) {
                copy_trimmed(info->command_set, sizeof(info->command_set), val, val_len);
            } else if (strcasecmp(key, "CLS") == 0 || strcasecmp(key, "CLASS") == 0) {
                copy_trimmed(info->device_class, sizeof(info->device_class), val, val_len);
            }
        }
        if (!semi) {
            break;
        }
        cursor = semi + 1;
    }
}

static void out_transfer_cb(usb_transfer_t *transfer)
{
    (void)transfer;
    s_ctx.out_in_flight = false;
    xSemaphoreGive(s_ctx.out_done_sem);
}

static void in_transfer_cb(usb_transfer_t *transfer)
{
    (void)transfer;
    s_ctx.in_in_flight = false;
    xSemaphoreGive(s_ctx.in_done_sem);
}

static void ctrl_transfer_cb(usb_transfer_t *transfer)
{
    s_ctx.ctrl_in_flight = false;
    if (s_ctx.disconnecting || !s_ctx.dev_hdl || !transfer) {
        xSemaphoreGive(s_ctx.ctrl_done_sem);
        return;
    }

    if (transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGW(TAG, "GET_DEVICE_ID status=%d", transfer->status);
        xSemaphoreGive(s_ctx.ctrl_done_sem);
        return;
    }

    int payload_len = transfer->actual_num_bytes - (int)sizeof(usb_setup_packet_t);
    if (payload_len <= 2) {
        ESP_LOGW(TAG, "GET_DEVICE_ID empty payload (%d bytes)", payload_len);
        xSemaphoreGive(s_ctx.ctrl_done_sem);
        return;
    }

    const uint8_t *payload = transfer->data_buffer + sizeof(usb_setup_packet_t);
    uint16_t declared_len = ((uint16_t)payload[0] << 8) | payload[1];
    int str_len = (declared_len > 2 && declared_len <= payload_len) ? (declared_len - 2) : (payload_len - 2);
    if (str_len > 0) {
        if (str_len > 500) {
            str_len = 500;
        }
        char buf[504];
        memcpy(buf, payload + 2, (size_t)str_len);
        buf[str_len] = '\0';

        xSemaphoreTake(s_ctx.state_mutex, portMAX_DELAY);
        parse_ieee1284_id(buf, &s_ctx.info);
        if (s_ctx.info.manufacturer[0] == '\0') {
            snprintf(s_ctx.info.manufacturer, sizeof(s_ctx.info.manufacturer), "USB-%04X", s_ctx.info.vid);
        }
        if (s_ctx.info.model[0] == '\0') {
            snprintf(s_ctx.info.model, sizeof(s_ctx.info.model), "Printer-%04X", s_ctx.info.pid);
        }
        usb_printer_info_t updated = s_ctx.info;
        xSemaphoreGive(s_ctx.state_mutex);

        ESP_LOGI(TAG, "IEEE 1284 ID: %s", updated.raw_device_id);
        ESP_LOGI(TAG, "Printer ID updated: %s %s CMD=[%s]",
                 updated.manufacturer, updated.model, updated.command_set);
        notify_state_change();
    }

    xSemaphoreGive(s_ctx.ctrl_done_sem);
}

static bool find_printer_interface(const usb_config_desc_t *cfg,
                                   uint8_t *out_iface_num,
                                   uint8_t *out_alt_setting,
                                   uint8_t *out_protocol,
                                   uint8_t *out_ep_out,
                                   uint16_t *out_ep_out_mps,
                                   uint8_t *out_ep_in)
{
    int offset = 0;
    uint16_t total = cfg->wTotalLength;
    const usb_standard_desc_t *desc = (const usb_standard_desc_t *)cfg;

    bool found = false;
    bool in_printer_iface = false;
    uint8_t cur_iface = 0;
    uint8_t cur_alt = 0;
    uint8_t cur_proto = 0;
    uint8_t cur_ep_out = 0;
    uint16_t cur_ep_out_mps = 0;
    uint8_t cur_ep_in = 0;

    int best_score = -1;

    while (desc && offset < total) {
        if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            if (in_printer_iface && cur_ep_out != 0) {
                int score = (cur_proto == 0x02) ? 3 : ((cur_proto == 0x01) ? 2 : 1);
                if (score > best_score) {
                    best_score = score;
                    *out_iface_num = cur_iface;
                    *out_alt_setting = cur_alt;
                    *out_protocol = cur_proto;
                    *out_ep_out = cur_ep_out;
                    *out_ep_out_mps = cur_ep_out_mps;
                    *out_ep_in = cur_ep_in;
                    found = true;
                }
            }

            const usb_intf_desc_t *intf = (const usb_intf_desc_t *)desc;
            in_printer_iface = (intf->bInterfaceClass == USB_CLASS_PRINTER);
            cur_iface = intf->bInterfaceNumber;
            cur_alt = intf->bAlternateSetting;
            cur_proto = intf->bInterfaceProtocol;
            cur_ep_out = 0;
            cur_ep_out_mps = 0;
            cur_ep_in = 0;
        } else if (in_printer_iface && desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)desc;
            if ((ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK) == USB_BM_ATTRIBUTES_XFER_BULK) {
                if ((ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) == 0) {
                    cur_ep_out = ep->bEndpointAddress;
                    cur_ep_out_mps = ep->wMaxPacketSize;
                } else {
                    cur_ep_in = ep->bEndpointAddress;
                }
            }
        }
        desc = usb_parse_next_descriptor(desc, total, &offset);
    }

    if (in_printer_iface && cur_ep_out != 0) {
        int score = (cur_proto == 0x02) ? 3 : ((cur_proto == 0x01) ? 2 : 1);
        if (score > best_score) {
            *out_iface_num = cur_iface;
            *out_alt_setting = cur_alt;
            *out_protocol = cur_proto;
            *out_ep_out = cur_ep_out;
            *out_ep_out_mps = cur_ep_out_mps;
            *out_ep_in = cur_ep_in;
            found = true;
        }
    }

    return found;
}

static void fetch_ieee1284_device_id(usb_printer_info_t *info)
{
    if (!s_ctx.dev_hdl || !s_ctx.ctrl_xfer) {
        return;
    }

    usb_setup_packet_t *setup = (usb_setup_packet_t *)s_ctx.ctrl_xfer->data_buffer;
    setup->bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN |
                           USB_BM_REQUEST_TYPE_TYPE_CLASS |
                           USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    setup->bRequest = USB_PRINTER_REQ_GET_DEVICE_ID;
    setup->wValue = 0;
    setup->wIndex = ((uint16_t)info->interface_num << 8) | info->alt_setting;
    setup->wLength = 512;

    s_ctx.ctrl_xfer->device_handle = s_ctx.dev_hdl;
    s_ctx.ctrl_xfer->bEndpointAddress = 0;
    s_ctx.ctrl_xfer->callback = ctrl_transfer_cb;
    s_ctx.ctrl_xfer->context = NULL;
    s_ctx.ctrl_xfer->num_bytes = sizeof(usb_setup_packet_t) + 512;

    xSemaphoreTake(s_ctx.ctrl_done_sem, 0);
    s_ctx.ctrl_in_flight = true;
    esp_err_t err = usb_host_transfer_submit_control(s_ctx.client_hdl, s_ctx.ctrl_xfer);
    if (err != ESP_OK) {
        s_ctx.ctrl_in_flight = false;
        ESP_LOGW(TAG, "GET_DEVICE_ID submit failed: %s", esp_err_to_name(err));
        return;
    }
}

static void close_printer_device(void)
{
    xSemaphoreTake(s_ctx.io_mutex, portMAX_DELAY);
    s_ctx.disconnecting = true;

    if (s_ctx.out_in_flight) {
        xSemaphoreGive(s_ctx.out_done_sem);
    }
    if (s_ctx.in_in_flight) {
        xSemaphoreGive(s_ctx.in_done_sem);
    }

    uint8_t iface = 0;
    usb_device_handle_t dev_hdl = NULL;
    xSemaphoreTake(s_ctx.state_mutex, portMAX_DELAY);
    iface = s_ctx.info.interface_num;
    dev_hdl = s_ctx.dev_hdl;
    s_ctx.dev_hdl = NULL;
    s_ctx.dev_addr = 0;
    memset(&s_ctx.info, 0, sizeof(s_ctx.info));
    xSemaphoreGive(s_ctx.state_mutex);

    if (s_ctx.out_xfer) {
        usb_host_transfer_free(s_ctx.out_xfer);
        s_ctx.out_xfer = NULL;
    }
    if (s_ctx.in_xfer) {
        usb_host_transfer_free(s_ctx.in_xfer);
        s_ctx.in_xfer = NULL;
    }
    if (s_ctx.ctrl_xfer) {
        usb_host_transfer_free(s_ctx.ctrl_xfer);
        s_ctx.ctrl_xfer = NULL;
    }
    if (dev_hdl) {
        usb_host_interface_release(s_ctx.client_hdl, dev_hdl, iface);
        usb_host_device_close(s_ctx.client_hdl, dev_hdl);
    }

    s_ctx.disconnecting = false;
    xSemaphoreGive(s_ctx.io_mutex);
    notify_state_change();
}

static void handle_new_device(uint8_t dev_addr)
{
    if (s_ctx.dev_hdl != NULL) {
        ESP_LOGW(TAG, "Another USB device attached (addr=%u), printer already active", dev_addr);
        return;
    }

    usb_device_handle_t dev_hdl = NULL;
    esp_err_t err = usb_host_device_open(s_ctx.client_hdl, dev_addr, &dev_hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_device_open failed: %s", esp_err_to_name(err));
        return;
    }

    const usb_device_desc_t *dev_desc = NULL;
    err = usb_host_get_device_descriptor(dev_hdl, &dev_desc);
    if (err != ESP_OK || !dev_desc) {
        ESP_LOGE(TAG, "get_device_descriptor failed: %s", esp_err_to_name(err));
        usb_host_device_close(s_ctx.client_hdl, dev_hdl);
        return;
    }

    const usb_config_desc_t *cfg_desc = NULL;
    err = usb_host_get_active_config_descriptor(dev_hdl, &cfg_desc);
    if (err != ESP_OK || !cfg_desc) {
        ESP_LOGE(TAG, "get_active_config_descriptor failed: %s", esp_err_to_name(err));
        usb_host_device_close(s_ctx.client_hdl, dev_hdl);
        return;
    }

    usb_printer_info_t info;
    memset(&info, 0, sizeof(info));
    info.vid = dev_desc->idVendor;
    info.pid = dev_desc->idProduct;

    if (!find_printer_interface(cfg_desc,
                                &info.interface_num,
                                &info.alt_setting,
                                &info.protocol,
                                &info.ep_out,
                                &info.ep_out_mps,
                                &info.ep_in)) {
        ESP_LOGW(TAG, "Attached USB device %04x:%04x is not a USB Printer Class (0x07)",
                 info.vid, info.pid);
        usb_host_device_close(s_ctx.client_hdl, dev_hdl);
        return;
    }

    err = usb_host_interface_claim(s_ctx.client_hdl, dev_hdl, info.interface_num, info.alt_setting);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_interface_claim failed: %s", esp_err_to_name(err));
        usb_host_device_close(s_ctx.client_hdl, dev_hdl);
        return;
    }

    usb_transfer_t *out_xfer = NULL;
    usb_transfer_t *in_xfer = NULL;
    usb_transfer_t *ctrl_xfer = NULL;
    if (usb_host_transfer_alloc(USB_BULK_OUT_BUFFER_SIZE, 0, &out_xfer) != ESP_OK ||
        usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + 512, 0, &ctrl_xfer) != ESP_OK ||
        (info.ep_in != 0 && usb_host_transfer_alloc(USB_BULK_IN_BUFFER_SIZE, 0, &in_xfer) != ESP_OK)) {
        ESP_LOGE(TAG, "Failed to allocate USB transfers");
        if (out_xfer) {
            usb_host_transfer_free(out_xfer);
        }
        if (in_xfer) {
            usb_host_transfer_free(in_xfer);
        }
        if (ctrl_xfer) {
            usb_host_transfer_free(ctrl_xfer);
        }
        usb_host_interface_release(s_ctx.client_hdl, dev_hdl, info.interface_num);
        usb_host_device_close(s_ctx.client_hdl, dev_hdl);
        return;
    }

    xSemaphoreTake(s_ctx.state_mutex, portMAX_DELAY);
    s_ctx.dev_hdl = dev_hdl;
    s_ctx.dev_addr = dev_addr;
    s_ctx.out_xfer = out_xfer;
    s_ctx.in_xfer = in_xfer;
    s_ctx.ctrl_xfer = ctrl_xfer;
    s_ctx.info = info;
    xSemaphoreGive(s_ctx.state_mutex);

    if (info.manufacturer[0] == '\0') {
        snprintf(info.manufacturer, sizeof(info.manufacturer), "USB-%04X", info.vid);
    }
    if (info.model[0] == '\0') {
        snprintf(info.model, sizeof(info.model), "Printer-%04X", info.pid);
    }
    info.connected = true;

    xSemaphoreTake(s_ctx.state_mutex, portMAX_DELAY);
    s_ctx.info = info;
    xSemaphoreGive(s_ctx.state_mutex);

    fetch_ieee1284_device_id(&s_ctx.info);

    ESP_LOGI(TAG, "Printer connected: %s %s (%04x:%04x) iface=%u proto=%u ep_out=0x%02x mps=%u",
             info.manufacturer, info.model, info.vid, info.pid,
             info.interface_num, info.protocol, info.ep_out, info.ep_out_mps);
    if (info.protocol == 0x04) {
        ESP_LOGI(TAG, "Note: printer exposes IPP-over-USB protocol (0x04)");
    }

    notify_state_change();
}

static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    (void)arg;
    switch (event_msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        ESP_LOGI(TAG, "USB device connected, addr=%u", event_msg->new_dev.address);
        handle_new_device(event_msg->new_dev.address);
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        ESP_LOGI(TAG, "USB device disconnected");
        if (s_ctx.dev_hdl && event_msg->dev_gone.dev_hdl == s_ctx.dev_hdl) {
            close_printer_device();
        }
        break;
    default:
        break;
    }
}

static void usb_host_daemon_task(void *arg)
{
    (void)arg;
    while (true) {
        uint32_t event_flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "usb_host_lib_handle_events err=%s", esp_err_to_name(err));
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void usb_host_client_task(void *arg)
{
    (void)arg;
    while (true) {
        usb_host_client_handle_events(s_ctx.client_hdl, portMAX_DELAY);
    }
}

esp_err_t usb_printer_init(usb_printer_state_cb_t state_cb)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.state_cb = state_cb;
    s_ctx.state_mutex = xSemaphoreCreateMutex();
    s_ctx.io_mutex = xSemaphoreCreateMutex();
    s_ctx.out_done_sem = xSemaphoreCreateBinary();
    s_ctx.in_done_sem = xSemaphoreCreateBinary();
    s_ctx.ctrl_done_sem = xSemaphoreCreateBinary();
    if (!s_ctx.state_mutex || !s_ctx.io_mutex || !s_ctx.out_done_sem ||
        !s_ctx.in_done_sem || !s_ctx.ctrl_done_sem) {
        return ESP_ERR_NO_MEM;
    }

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        return err;
    }

    const usb_host_client_config_t client_cfg = {
        .is_synchronous = false,
        .max_num_event_msg = USB_CLIENT_EVENT_MSG_MAX,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    err = usb_host_client_register(&client_cfg, &s_ctx.client_hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_client_register failed: %s", esp_err_to_name(err));
        return err;
    }

    xTaskCreatePinnedToCore(usb_host_daemon_task, "usb_daemon", 4096, NULL, 5, NULL, 0);
    xTaskCreatePinnedToCore(usb_host_client_task, "usb_client", 6144, NULL, 5, NULL, 0);

    ESP_LOGI(TAG, "USB Host printer driver initialized");
    return ESP_OK;
}

bool usb_printer_is_connected(void)
{
    bool connected;
    xSemaphoreTake(s_ctx.state_mutex, portMAX_DELAY);
    connected = s_ctx.info.connected && s_ctx.dev_hdl != NULL;
    xSemaphoreGive(s_ctx.state_mutex);
    return connected;
}

void usb_printer_get_info(usb_printer_info_t *out_info)
{
    if (!out_info) {
        return;
    }
    xSemaphoreTake(s_ctx.state_mutex, portMAX_DELAY);
    *out_info = s_ctx.info;
    xSemaphoreGive(s_ctx.state_mutex);
}

bool usb_printer_is_ipp_usb(void)
{
    xSemaphoreTake(s_ctx.state_mutex, portMAX_DELAY);
    bool ok = s_ctx.info.connected && s_ctx.info.protocol == 0x04 &&
              s_ctx.info.ep_out != 0 && s_ctx.info.ep_in != 0;
    xSemaphoreGive(s_ctx.state_mutex);
    return ok;
}

esp_err_t usb_printer_read(uint8_t *buf, size_t max_len, size_t *out_len, uint32_t timeout_ms)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!buf || max_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_ctx.io_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t result = ESP_OK;
    if (s_ctx.disconnecting || !s_ctx.dev_hdl || !s_ctx.in_xfer ||
        !s_ctx.info.connected || s_ctx.info.ep_in == 0) {
        xSemaphoreGive(s_ctx.io_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    size_t req_len = (max_len > s_ctx.in_xfer->data_buffer_size)
                         ? s_ctx.in_xfer->data_buffer_size
                         : max_len;
    if (s_ctx.info.ep_out_mps > 0) {
        size_t mps = s_ctx.info.ep_out_mps;
        req_len = (req_len / mps) * mps;
        if (req_len == 0) {
            req_len = mps;
        }
    }
    s_ctx.in_xfer->device_handle = s_ctx.dev_hdl;
    s_ctx.in_xfer->bEndpointAddress = s_ctx.info.ep_in;
    s_ctx.in_xfer->callback = in_transfer_cb;
    s_ctx.in_xfer->context = NULL;
    s_ctx.in_xfer->num_bytes = (int)req_len;

    xSemaphoreTake(s_ctx.in_done_sem, 0);
    s_ctx.in_in_flight = true;
    esp_err_t err = usb_host_transfer_submit(s_ctx.in_xfer);
    if (err != ESP_OK) {
        s_ctx.in_in_flight = false;
        xSemaphoreGive(s_ctx.io_mutex);
        return err;
    }
    if (xSemaphoreTake(s_ctx.in_done_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        xSemaphoreGive(s_ctx.io_mutex);
        return ESP_ERR_TIMEOUT;
    }
    if (s_ctx.disconnecting || !s_ctx.info.connected) {
        result = ESP_ERR_INVALID_STATE;
    } else if (s_ctx.in_xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        result = ESP_FAIL;
    } else if (out_len) {
        size_t got = (size_t)s_ctx.in_xfer->actual_num_bytes;
        if (got > max_len) got = max_len;
        memcpy(buf, s_ctx.in_xfer->data_buffer, got);
        *out_len = got;
    }
    xSemaphoreGive(s_ctx.io_mutex);
    return result;
}

esp_err_t usb_printer_write(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!data || len == 0) {
        return ESP_OK;
    }

    if (xSemaphoreTake(s_ctx.io_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t result = ESP_OK;
    size_t sent = 0;

    while (sent < len) {
        if (s_ctx.disconnecting || !s_ctx.dev_hdl || !s_ctx.out_xfer || !s_ctx.info.connected) {
            result = ESP_ERR_INVALID_STATE;
            break;
        }

        size_t chunk = len - sent;
        if (chunk > s_ctx.out_xfer->data_buffer_size) {
            chunk = s_ctx.out_xfer->data_buffer_size;
        }

        memcpy(s_ctx.out_xfer->data_buffer, data + sent, chunk);
        s_ctx.out_xfer->device_handle = s_ctx.dev_hdl;
        s_ctx.out_xfer->bEndpointAddress = s_ctx.info.ep_out;
        s_ctx.out_xfer->callback = out_transfer_cb;
        s_ctx.out_xfer->context = NULL;
        s_ctx.out_xfer->num_bytes = (int)chunk;

        xSemaphoreTake(s_ctx.out_done_sem, 0);
        s_ctx.out_in_flight = true;
        esp_err_t err = usb_host_transfer_submit(s_ctx.out_xfer);
        if (err != ESP_OK) {
            s_ctx.out_in_flight = false;
            ESP_LOGE(TAG, "USB OUT submit failed: %s", esp_err_to_name(err));
            result = err;
            break;
        }

        if (xSemaphoreTake(s_ctx.out_done_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
            ESP_LOGE(TAG, "USB OUT transfer timeout");
            result = ESP_ERR_TIMEOUT;
            break;
        }

        if (s_ctx.disconnecting || !s_ctx.info.connected) {
            result = ESP_ERR_INVALID_STATE;
            break;
        }

        if (s_ctx.out_xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
            ESP_LOGE(TAG, "USB OUT status=%d", s_ctx.out_xfer->status);
            result = ESP_FAIL;
            break;
        }

        sent += chunk;
    }

    xSemaphoreGive(s_ctx.io_mutex);
    return result;
}

esp_err_t usb_printer_print_test_page(const char *hostname, const char *ip_str)
{
    if (!usb_printer_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }

    usb_printer_info_t info;
    usb_printer_get_info(&info);

    if (strstr(info.command_set, "HBP") != NULL || info.vid == 0x0550 || info.vid == 0x04f9) {
        ESP_LOGI(TAG, "Printing graphical HBP test page for %s %s", info.manufacturer, info.model);
        return hbp_print_test_page(hostname, ip_str, info.manufacturer, info.model,
                                   info.vid, info.pid, info.command_set);
    }

    char payload[640];
    int len = snprintf(payload, sizeof(payload),
                       "=== ESP32-S3 Wireless Print Server Test Page ===\r\n"
                       "Host   : %s.local\r\n"
                       "IP     : %s\r\n"
                       "Port   : 9100 (Raw TCP)\r\n"
                       "Printer: %s %s\r\n"
                       "USB ID : %04X:%04X\r\n"
                       "CMD    : %s\r\n"
                       "------------------------------------------------\r\n"
                       "If you can read this page, USB Host is working!\r\n"
                       "\r\n\r\n\f",
                       hostname ? hostname : "printer",
                       ip_str ? ip_str : "0.0.0.0",
                       info.manufacturer,
                       info.model,
                       info.vid,
                       info.pid,
                       info.command_set[0] ? info.command_set : "(unknown)");
    if (len <= 0) {
        return ESP_FAIL;
    }
    return usb_printer_write((const uint8_t *)payload, (size_t)len, 5000);
}
