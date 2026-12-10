/*
 * ugreen-max5c — Zero-dependency native GTK4 (Dark Mode HIG) controller
 * for UGREEN HiTune Max5c headphones.
 *
 * Dependencies: GTK 4 only (includes GLib, GIO/GDBus, Cairo, Pango).
 * Dual-transport protocol engine (zero external BT libs):
 *   1. Primary (when Classic/ACL is connected): Linux kernel AF_BLUETOOTH /
 *      BTPROTO_RFCOMM socket (channel 1) integrated into GLib mainloop.
 *   2. Fallback (when BLE-only, e.g. another phone holds Classic BT):
 *      Native BlueZ GDBus BLE GATT (7777... for UG1 + ae01 for JieLi RCSP).
 *
 * Build:
 *   cc -O2 -Wall -Wextra -std=c11 -o ugreen-max5c ugreen-max5c.c $(pkg-config --cflags --libs gtk4) -lm
 */

#include <errno.h>
#include <fcntl.h>
#include <gtk/gtk.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* ---- Linux kernel Bluetooth RFCOMM constants (zero bluez-libs header dep) ---- */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_RFCOMM
#define BTPROTO_RFCOMM 3
#endif

typedef struct {
    sa_family_t rc_family;
    uint8_t rc_bdaddr[6]; /* Little-endian */
    uint8_t rc_channel;
} SockAddrRc;

/* ---- Protocol & BlueZ UUIDs ---- */
#define UUID_UG1_7777   "77777777-7777-7777-7777-777777777777"
#define UUID_UG1_WRITE  "09412640-bce6-11e5-9e04-0002a5d5c51b"
#define UUID_UG1_NOTIFY "18ac9920-bce6-11e5-ae01-0002a5d5c51b"
#define UUID_RCSP_WRITE "0000ae01-0000-1000-8000-00805f9b34fb"
#define UUID_A2DP_SINK  "0000110b-0000-1000-8000-00805f9b34fb"

/* UG1 opcodes */
#define UG1_CMD_VERSION      0x01
#define UG1_CMD_DEVICE_STATE 0x04
#define UG1_CMD_DUAL_CONNECT 0x06
#define UG1_CMD_ANC          0x09
#define UG1_CMD_PROMPT_LANG  0x0C
#define UG1_CMD_CONN_DEVICES 0x0D
#define UG1_CMD_PROMPT_VOL   0x11

/* UG1 ANC byte values */
#define ANC_VAL_OFF          0xD0
#define ANC_VAL_TRANSPARENT  0xD2
#define ANC_VAL_ADAPTIVE     0xD1
#define ANC_VAL_DEEP         0xA1
#define ANC_VAL_MEDIUM       0xB1
#define ANC_VAL_LIGHT        0xC1

/* JieLi RCSP opcodes */
#define RCSP_CMD_DISC_CLASSIC 0x06
#define RCSP_CMD_REBOOT       0xE7

typedef enum {
    ANC_MODE_OFF = 0,
    ANC_MODE_TRANSPARENCY = 1,
    ANC_MODE_ANC = 2,
} AncMode;

typedef enum {
    ANC_DEPTH_ADAPTIVE = 0,
    ANC_DEPTH_DEEP = 1,
    ANC_DEPTH_MEDIUM = 2,
    ANC_DEPTH_LIGHT = 3,
} AncDepth;

typedef struct {
    bool present;
    uint8_t slot;
    char name[96];
    uint8_t raw_mac[6]; /* Little-endian as sent by UG1 0x0D */
    char mac_str[18];   /* Normal big-endian XX:XX:XX:XX:XX:XX */
    bool is_this_pc;
} RemotePeer;

typedef struct {
    char *char_path;
    uint8_t data[64];
    size_t len;
    char write_type[16];
} GattTxItem;

#define TX_QUEUE_CAP 32
#define RX_BUF_CAP   1024

typedef struct {
    GtkApplication *gtk_app;
    GtkWidget *window;

    /* D-Bus / BlueZ handles */
    GDBusConnection *bus;
    guint notify_sub_id;
    char *adapter_mac;
    char *device_path;
    char *device_mac;
    char *device_name;
    char *ug1_write_path;
    char *ug1_notify_path;
    char *rcsp_write_path;
    bool ble_notifying;
    bool bt_connected;
    uint8_t rcsp_seq;

    /* Native RFCOMM SPP transport (channel 1) */
    int rfcomm_fd;
    GIOChannel *rfcomm_chan;
    guint rfcomm_watch_id;
    bool rfcomm_connecting;
    uint8_t rx_buf[RX_BUF_CAP];
    size_t rx_len;

    /* Serialized GATT write queue (BLE fallback) */
    GattTxItem tx_queue[TX_QUEUE_CAP];
    int tx_head;
    int tx_tail;
    int tx_count;
    bool tx_in_flight;

    /* Device state from UG1 */
    int battery;        /* -1 if unknown, 0..100 */
    char fw_version[32];
    AncMode anc_mode;
    AncDepth anc_depth;
    bool dual_link;
    bool ldac_on;
    int prompt_lang;    /* 0 = English, 1 = Chinese, 2 = Tone */
    int prompt_vol;     /* 1..15 */
    int peer_count;
    RemotePeer peers[2];

    /* PipeWire state (via wpctl) */
    int pw_device_id;
    int pw_sink_id;
    bool pw_is_default;
    bool pw_muted;
    double pw_volume;
    char pw_codec[16];
    char pw_profile[16];
    guint vol_debounce_id;
    guint poll_timer_id;

    bool updating_ui;
    bool shutting_down;

    /* Header & summary widgets */
    GtkWidget *hdr_title;
    GtkWidget *hdr_subtitle;
    GtkWidget *battery_bar;
    GtkWidget *battery_label;
    GtkWidget *codec_tag;
    GtkWidget *profile_tag;

    /* Audio widgets */
    GtkWidget *mute_btn;
    GtkWidget *vol_scale;
    GtkWidget *vol_label;

    /* Noise Control widgets */
    GtkWidget *btn_anc;
    GtkWidget *btn_trans;
    GtkWidget *btn_off;
    GtkWidget *depth_revealer;
    GtkWidget *btn_depth[4]; /* Adaptive, Deep, Medium, Light */

    /* Connected Devices widgets */
    GtkWidget *devices_listbox;
    GtkWidget *dual_switch;

    /* Popover menu controls */
    GtkWidget *btn_power_reboot;
    GtkWidget *btn_power_shut;
    GtkWidget *lang_en_btn;
    GtkWidget *lang_zh_btn;
    GtkWidget *lang_tone_btn;
    GtkWidget *pvol_scale;
    GtkWidget *pvol_label;
    GtkWidget *menu_fw_label;

    /* Status toast revealer */
    GtkWidget *toast_revealer;
    GtkWidget *toast_label;
    guint toast_timer_id;

    char *cli_mac;
} App;

/* ---- Forward declarations ---- */
static void update_ui(App *app);
static void refresh_pipewire(App *app);
static void query_device_all(App *app);
static void bluez_discover(App *app);
static void rfcomm_connect_async(App *app);
static void rfcomm_close(App *app);
static void on_start_notify_done(GObject *src, GAsyncResult *res, gpointer user_data);

/* ---- Utilities ---- */
static uint16_t crc16_modbus(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 1) crc = (uint16_t)((crc >> 1) ^ 0xA001);
            else crc >>= 1;
        }
    }
    return crc;
}

static bool parse_mac_le(const char *mac, uint8_t out[6]) {
    unsigned int b[6];
    if (!mac || sscanf(mac, "%x:%x:%x:%x:%x:%x",
                       &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) out[i] = (uint8_t)b[i];
    return true;
}

static gboolean clear_toast_cb(gpointer user_data) {
    App *app = user_data;
    app->toast_timer_id = 0;
    if (app->toast_revealer) {
        gtk_revealer_set_reveal_child(GTK_REVEALER(app->toast_revealer), FALSE);
    }
    return G_SOURCE_REMOVE;
}

static void show_toast(App *app, const char *msg) {
    if (!app->toast_label || !app->toast_revealer) return;
    gtk_label_set_text(GTK_LABEL(app->toast_label), msg);
    gtk_revealer_set_reveal_child(GTK_REVEALER(app->toast_revealer), TRUE);
    if (app->toast_timer_id) g_source_remove(app->toast_timer_id);
    app->toast_timer_id = g_timeout_add_seconds(3, clear_toast_cb, app);
}

static void raw_mac_to_normal_str(const uint8_t raw[6], char out[18]) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             raw[5], raw[4], raw[3], raw[2], raw[1], raw[0]);
}

static bool has_control_link(const App *app) {
    return (app->rfcomm_fd >= 0) || (app->ble_notifying && app->ug1_write_path != NULL);
}

/* ---- UG1 Frame Decoder ---- */
static void decode_anc_byte(App *app, uint8_t val) {
    switch (val) {
    case 0x00: case 0xA0: case 0xB0: case 0xC0: case 0xD0:
        app->anc_mode = ANC_MODE_OFF;
        break;
    case 0x02: case 0xA2: case 0xB2: case 0xC2: case 0xD2:
        app->anc_mode = ANC_MODE_TRANSPARENCY;
        break;
    case 0x01: case 0xA1: case 0xB1: case 0xC1: case 0xD1:
        app->anc_mode = ANC_MODE_ANC;
        break;
    default:
        break;
    }
    if (val >= 0xA0 && val <= 0xA2) app->anc_depth = ANC_DEPTH_DEEP;
    else if (val >= 0xB0 && val <= 0xB2) app->anc_depth = ANC_DEPTH_MEDIUM;
    else if (val >= 0xC0 && val <= 0xC2) app->anc_depth = ANC_DEPTH_LIGHT;
    else if ((val >= 0xD0 && val <= 0xD2) || val <= 0x02) app->anc_depth = ANC_DEPTH_ADAPTIVE;
}

static uint8_t encode_anc_byte(AncMode mode, AncDepth depth) {
    if (mode == ANC_MODE_OFF) return ANC_VAL_OFF;
    if (mode == ANC_MODE_TRANSPARENCY) return ANC_VAL_TRANSPARENT;
    switch (depth) {
    case ANC_DEPTH_DEEP:     return ANC_VAL_DEEP;
    case ANC_DEPTH_MEDIUM:   return ANC_VAL_MEDIUM;
    case ANC_DEPTH_LIGHT:    return ANC_VAL_LIGHT;
    case ANC_DEPTH_ADAPTIVE:
    default:                 return ANC_VAL_ADAPTIVE;
    }
}

static size_t ug1_hw_payload_len(uint8_t ev) {
    switch (ev) {
    case 1: return 3;
    case 8: return 0;
    case 9: return 2;
    default: return 1;
    }
}

static void handle_ug1_frame(App *app, const uint8_t *buf, size_t len) {
    if (len < 5) return;

    if (buf[0] == 0x85 && buf[1] == 0x86 && buf[2] == 0x87) {
        uint8_t ev = buf[4];
        if (ev == 0x01 && len >= 8) {
            for (int i = 0; i < 3; i++) {
                if (buf[5 + i] <= 100) {
                    app->battery = buf[5 + i];
                    break;
                }
            }
        } else if (ev == 0x02 && len >= 6) {
            decode_anc_byte(app, buf[5]);
        } else if (ev == 0x0C && len >= 6) {
            app->dual_link = (buf[5] != 0);
        }
        update_ui(app);
        return;
    }

    if (len < 8 || buf[0] != 0xDD || buf[1] != 0xEE || buf[2] != 0xFF) return;

    uint8_t cmd = buf[3];
    uint8_t plen = buf[5];
    if (len < (size_t)(8 + plen)) return;
    const uint8_t *p = buf + 6;

    switch (cmd) {
    case UG1_CMD_VERSION:
        if (plen >= 3 && (p[0] || p[1] || p[2])) {
            snprintf(app->fw_version, sizeof(app->fw_version), "v%u.%u.%u", p[0], p[1], p[2]);
        } else if (plen >= 6 && (p[3] || p[4] || p[5])) {
            snprintf(app->fw_version, sizeof(app->fw_version), "v%u.%u.%u", p[3], p[4], p[5]);
        }
        break;

    case UG1_CMD_DEVICE_STATE:
        if (plen >= 8) {
            for (int i = 0; i < 3; i++) {
                if (p[i] <= 100) {
                    app->battery = p[i];
                    break;
                }
            }
            decode_anc_byte(app, p[3]);
            app->dual_link = (p[5] != 0);
            app->ldac_on = (p[7] != 0);
            if (app->ldac_on) app->dual_link = false;
            if (plen > 16) app->prompt_lang = p[16];
            if (plen > 19 && p[19] >= 1 && p[19] <= 15) app->prompt_vol = p[19];
        }
        break;

    case UG1_CMD_DUAL_CONNECT:
        if (plen >= 1) app->dual_link = (p[0] != 0);
        break;

    case UG1_CMD_ANC:
        if (plen >= 1) decode_anc_byte(app, p[0]);
        break;

    case UG1_CMD_PROMPT_LANG:
        if (plen >= 1) app->prompt_lang = p[0];
        break;

    case UG1_CMD_PROMPT_VOL:
        if (plen >= 1 && p[0] >= 1 && p[0] <= 15) app->prompt_vol = p[0];
        break;

    case UG1_CMD_CONN_DEVICES:
        if (plen >= 2) {
            uint8_t total = p[0];
            uint8_t slot = p[1];
            app->peer_count = total;
            if (total == 0 || slot == 0) {
                memset(app->peers, 0, sizeof(app->peers));
            } else if (slot >= 1 && slot <= 2 && plen >= 8) {
                if (total == 1) {
                    memset(&app->peers[slot == 1 ? 1 : 0], 0, sizeof(RemotePeer));
                }
                RemotePeer *peer = &app->peers[slot - 1];
                memset(peer, 0, sizeof(*peer));
                peer->present = true;
                peer->slot = slot;
                size_t name_len = (size_t)(plen - 8);
                if (name_len >= sizeof(peer->name)) name_len = sizeof(peer->name) - 1;
                memcpy(peer->name, p + 2, name_len);
                peer->name[name_len] = '\0';
                memcpy(peer->raw_mac, p + plen - 6, 6);
                raw_mac_to_normal_str(peer->raw_mac, peer->mac_str);

                if (app->adapter_mac && g_ascii_strcasecmp(peer->mac_str, app->adapter_mac) == 0) {
                    peer->is_this_pc = true;
                } else {
                    const char *host = g_get_host_name();
                    if (host && g_ascii_strcasecmp(peer->name, host) == 0) {
                        peer->is_this_pc = true;
                    }
                }
            }
        }
        break;

    default:
        break;
    }

    update_ui(app);
}

/* Stream deframer for RFCOMM (handles concatenated or partial reads) */
static void ug1_feed_stream(App *app, const uint8_t *data, size_t n) {
    if (n == 0) return;
    if (app->rx_len + n > RX_BUF_CAP) {
        app->rx_len = 0;
        if (n > RX_BUF_CAP) return;
    }
    memcpy(app->rx_buf + app->rx_len, data, n);
    app->rx_len += n;

    size_t pos = 0;
    while (pos + 5 <= app->rx_len) {
        const uint8_t *b = app->rx_buf + pos;
        if (b[0] == 0x85 && b[1] == 0x86 && b[2] == 0x87) {
            size_t need = 5 + ug1_hw_payload_len(b[4]);
            if (pos + need > app->rx_len) break;
            handle_ug1_frame(app, b, need);
            pos += need;
        } else if (b[0] == 0xDD && b[1] == 0xEE && b[2] == 0xFF) {
            if (pos + 8 > app->rx_len) break;
            size_t need = 8 + (size_t)b[5];
            if (need > 256) {
                pos++;
                continue;
            }
            if (pos + need > app->rx_len) break;
            handle_ug1_frame(app, b, need);
            pos += need;
        } else {
            pos++;
        }
    }

    if (pos > 0) {
        size_t rem = app->rx_len - pos;
        if (rem > 0) memmove(app->rx_buf, app->rx_buf + pos, rem);
        app->rx_len = rem;
    }
}

/* ---- Transport 1: Native Linux Kernel RFCOMM (Channel 1) ---- */
static void rfcomm_close(App *app) {
    if (app->rfcomm_watch_id) {
        g_source_remove(app->rfcomm_watch_id);
        app->rfcomm_watch_id = 0;
    }
    if (app->rfcomm_chan) {
        g_io_channel_unref(app->rfcomm_chan);
        app->rfcomm_chan = NULL;
    }
    if (app->rfcomm_fd >= 0) {
        close(app->rfcomm_fd);
        app->rfcomm_fd = -1;
    }
    app->rx_len = 0;
}

static gboolean on_rfcomm_io(GIOChannel *src, GIOCondition cond, gpointer user_data) {
    (void)src;
    App *app = user_data;

    if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        rfcomm_close(app);
        update_ui(app);
        return G_SOURCE_REMOVE;
    }

    if (cond & G_IO_IN) {
        uint8_t tmp[256];
        ssize_t r = read(app->rfcomm_fd, tmp, sizeof(tmp));
        if (r <= 0) {
            if (r < 0 && (errno == EAGAIN || errno == EINTR)) return G_SOURCE_CONTINUE;
            rfcomm_close(app);
            update_ui(app);
            return G_SOURCE_REMOVE;
        }
        ug1_feed_stream(app, tmp, (size_t)r);
    }
    return G_SOURCE_CONTINUE;
}

static void rfcomm_connect_worker(GTask *task, gpointer source_obj, gpointer task_data, GCancellable *canc) {
    (void)source_obj; (void)canc;
    const char *mac = (const char *)task_data;
    uint8_t bdaddr[6];
    if (!parse_mac_le(mac, bdaddr)) {
        g_task_return_int(task, -1);
        return;
    }

    int fd = socket(AF_BLUETOOTH, SOCK_STREAM, BTPROTO_RFCOMM);
    if (fd < 0) {
        g_task_return_int(task, -1);
        return;
    }

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    SockAddrRc addr;
    memset(&addr, 0, sizeof(addr));
    addr.rc_family = AF_BLUETOOTH;
    memcpy(addr.rc_bdaddr, bdaddr, 6);
    addr.rc_channel = 1;

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        g_task_return_int(task, -1);
        return;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    g_task_return_int(task, fd);
}

static void ble_start_notify(App *app) {
    if (!app->bus || !app->ug1_notify_path || app->ble_notifying) return;
    g_dbus_connection_call(app->bus,
                           "org.bluez",
                           app->ug1_notify_path,
                           "org.bluez.GattCharacteristic1",
                           "StartNotify",
                           NULL,
                           NULL,
                           G_DBUS_CALL_FLAGS_NONE,
                           2500,
                           NULL,
                           on_start_notify_done,
                           app);
}

static void on_rfcomm_connect_done(GObject *src, GAsyncResult *res, gpointer user_data) {
    (void)src;
    App *app = user_data;
    app->rfcomm_connecting = false;

    int fd = (int)g_task_propagate_int(G_TASK(res), NULL);
    if (fd < 0) {
        /* Classic/ACL unavailable -> fall back to BLE GATT */
        ble_start_notify(app);
        update_ui(app);
        return;
    }
    if (app->shutting_down) {
        close(fd);
        return;
    }

    rfcomm_close(app);
    app->rfcomm_fd = fd;
    app->rfcomm_chan = g_io_channel_unix_new(fd);
    g_io_channel_set_encoding(app->rfcomm_chan, NULL, NULL);
    g_io_channel_set_buffered(app->rfcomm_chan, FALSE);
    app->rfcomm_watch_id = g_io_add_watch(app->rfcomm_chan,
                                          G_IO_IN | G_IO_HUP | G_IO_ERR | G_IO_NVAL,
                                          on_rfcomm_io,
                                          app);
    query_device_all(app);
    update_ui(app);
}

static void rfcomm_connect_async(App *app) {
    if (app->rfcomm_fd >= 0 || app->rfcomm_connecting || !app->device_mac || !app->device_mac[0]) {
        return;
    }
    app->rfcomm_connecting = true;
    GTask *task = g_task_new(NULL, NULL, on_rfcomm_connect_done, app);
    g_task_set_task_data(task, g_strdup(app->device_mac), g_free);
    g_task_run_in_thread(task, rfcomm_connect_worker);
    g_object_unref(task);
}

/* ---- Transport 2: BlueZ D-Bus GATT Serialized Write Queue (BLE Fallback) ---- */
static void gatt_pump_queue(App *app);

static void on_gatt_write_done(GObject *src, GAsyncResult *res, gpointer user_data) {
    App *app = user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (ret) g_variant_unref(ret);
    if (err) {
        if (strstr(err->message, "Not connected")) {
            app->ble_notifying = false;
            while (app->tx_count > 0) {
                g_clear_pointer(&app->tx_queue[app->tx_head].char_path, g_free);
                app->tx_head = (app->tx_head + 1) % TX_QUEUE_CAP;
                app->tx_count--;
            }
            update_ui(app);
        } else {
            g_warning("GATT WriteValue failed: %s", err->message);
        }
        g_error_free(err);
    }
    app->tx_in_flight = false;
    gatt_pump_queue(app);
}

static void gatt_pump_queue(App *app) {
    if (!app->bus || app->tx_in_flight || app->tx_count == 0) return;

    GattTxItem item = app->tx_queue[app->tx_head];
    app->tx_queue[app->tx_head].char_path = NULL;
    app->tx_head = (app->tx_head + 1) % TX_QUEUE_CAP;
    app->tx_count--;

    GVariantBuilder arr;
    g_variant_builder_init(&arr, G_VARIANT_TYPE("ay"));
    for (size_t i = 0; i < item.len; i++) {
        g_variant_builder_add(&arr, "y", item.data[i]);
    }

    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "type", g_variant_new_string(item.write_type));

    app->tx_in_flight = true;
    GVariant *params = g_variant_new("(aya{sv})", &arr, &opts);
    g_dbus_connection_call(app->bus,
                           "org.bluez",
                           item.char_path,
                           "org.bluez.GattCharacteristic1",
                           "WriteValue",
                           params,
                           NULL,
                           G_DBUS_CALL_FLAGS_NONE,
                           3000,
                           NULL,
                           on_gatt_write_done,
                           app);
    g_free(item.char_path);
}

static bool gatt_write_bytes(App *app, const char *char_path, const uint8_t *data, size_t len, const char *write_type) {
    if (!app->bus || !char_path || len > sizeof(app->tx_queue[0].data)) return false;
    if (app->tx_count >= TX_QUEUE_CAP) return false;

    GattTxItem *slot = &app->tx_queue[app->tx_tail];
    slot->char_path = g_strdup(char_path);
    memcpy(slot->data, data, len);
    slot->len = len;
    g_strlcpy(slot->write_type, write_type, sizeof(slot->write_type));

    app->tx_tail = (app->tx_tail + 1) % TX_QUEUE_CAP;
    app->tx_count++;

    gatt_pump_queue(app);
    return true;
}

/* ---- Unified UG1 & RCSP Send ---- */
static bool ug1_send(App *app, uint8_t cmd, const uint8_t *payload, uint8_t plen) {
    uint8_t buf[64];
    if ((size_t)plen + 7 > sizeof(buf)) return false;

    buf[0] = 0xAA;
    buf[1] = 0xBB;
    buf[2] = 0xCC;
    buf[3] = cmd;
    buf[4] = plen;
    if (plen > 0 && payload) memcpy(buf + 5, payload, plen);
    uint16_t crc = crc16_modbus(buf + 3, 2 + plen);
    buf[5 + plen] = (uint8_t)(crc & 0xFF);
    buf[6 + plen] = (uint8_t)((crc >> 8) & 0xFF);
    size_t total = 7 + plen;

    /* Prefer live RFCOMM socket when Classic BT is up */
    if (app->rfcomm_fd >= 0) {
        ssize_t w = write(app->rfcomm_fd, buf, total);
        if (w == (ssize_t)total) return true;
        rfcomm_close(app);
    }

    /* Fallback to BLE GATT when only LE is connected */
    if (app->ble_notifying && app->ug1_write_path) {
        return gatt_write_bytes(app, app->ug1_write_path, buf, total, "request");
    }

    show_toast(app, "Control channel offline — click Refresh");
    rfcomm_connect_async(app);
    return false;
}

static bool rcsp_send(App *app, uint8_t opcode, const uint8_t *params, uint16_t plen) {
    if (!app->ble_notifying || !app->rcsp_write_path) {
        show_toast(app, "Power command requires active BLE link");
        return false;
    }
    uint8_t buf[64];
    uint16_t body_len = (uint16_t)(1 + plen);
    if ((size_t)body_len + 8 > sizeof(buf)) return false;

    buf[0] = 0xFE;
    buf[1] = 0xDC;
    buf[2] = 0xBA;
    buf[3] = 0xC0;
    buf[4] = opcode;
    buf[5] = (uint8_t)((body_len >> 8) & 0xFF);
    buf[6] = (uint8_t)(body_len & 0xFF);
    buf[7] = ++app->rcsp_seq;
    if (plen > 0 && params) memcpy(buf + 8, params, plen);
    buf[8 + plen] = 0xEF;

    return gatt_write_bytes(app, app->rcsp_write_path, buf, 9 + plen, "command");
}

static void on_dbus_props_changed(GDBusConnection *conn,
                                  const gchar *sender_name,
                                  const gchar *object_path,
                                  const gchar *interface_name,
                                  const gchar *signal_name,
                                  GVariant *parameters,
                                  gpointer user_data) {
    (void)conn; (void)sender_name; (void)interface_name; (void)signal_name;
    App *app = user_data;

    const char *changed_iface = NULL;
    GVariant *changed_props = NULL;
    GVariant *invalidated = NULL;
    g_variant_get(parameters, "(&s@a{sv}@as)", &changed_iface, &changed_props, &invalidated);

    if (app->ug1_notify_path && g_strcmp0(object_path, app->ug1_notify_path) == 0 &&
        g_strcmp0(changed_iface, "org.bluez.GattCharacteristic1") == 0) {
        GVariant *val = g_variant_lookup_value(changed_props, "Value", G_VARIANT_TYPE("ay"));
        if (val) {
            gsize n = 0;
            const uint8_t *bytes = g_variant_get_fixed_array(val, &n, 1);
            if (bytes && n > 0) handle_ug1_frame(app, bytes, n);
            g_variant_unref(val);
        }
        GVariant *ntf = g_variant_lookup_value(changed_props, "Notifying", G_VARIANT_TYPE_BOOLEAN);
        if (ntf) {
            app->ble_notifying = g_variant_get_boolean(ntf);
            g_variant_unref(ntf);
            update_ui(app);
        }
    } else if (app->device_path && g_strcmp0(object_path, app->device_path) == 0 &&
               g_strcmp0(changed_iface, "org.bluez.Device1") == 0) {
        GVariant *conn_v = g_variant_lookup_value(changed_props, "Connected", G_VARIANT_TYPE_BOOLEAN);
        if (conn_v) {
            app->bt_connected = g_variant_get_boolean(conn_v);
            g_variant_unref(conn_v);
            if (!app->bt_connected) {
                rfcomm_close(app);
                app->ble_notifying = false;
            } else {
                rfcomm_connect_async(app);
            }
            refresh_pipewire(app);
            update_ui(app);
        }
    }

    if (changed_props) g_variant_unref(changed_props);
    if (invalidated) g_variant_unref(invalidated);
}

static gboolean delayed_query_cb(gpointer user_data) {
    App *app = user_data;
    refresh_pipewire(app);
    query_device_all(app);
    return G_SOURCE_REMOVE;
}

static gboolean reenable_dual_after_disc_cb(gpointer user_data) {
    App *app = user_data;
    uint8_t on = 1;
    ug1_send(app, UG1_CMD_DUAL_CONNECT, &on, 1);
    g_timeout_add(500, delayed_query_cb, app);
    return G_SOURCE_REMOVE;
}

static void query_device_all(App *app) {
    if (!has_control_link(app)) return;
    uint8_t z = 0;
    ug1_send(app, UG1_CMD_DEVICE_STATE, &z, 1);
    ug1_send(app, UG1_CMD_CONN_DEVICES, &z, 1);
    if (app->fw_version[0] == '\0') {
        ug1_send(app, UG1_CMD_VERSION, &z, 1);
    }
}

static void on_start_notify_done(GObject *src, GAsyncResult *res, gpointer user_data) {
    App *app = user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (ret) {
        g_variant_unref(ret);
        app->ble_notifying = true;
    } else if (err) {
        if (strstr(err->message, "Already")) {
            app->ble_notifying = true;
        } else {
            /* Normal when headset is on ACL/Classic only without LE */
            app->ble_notifying = false;
        }
        g_error_free(err);
    }
    if (app->ble_notifying && app->rfcomm_fd < 0) {
        query_device_all(app);
    }
    update_ui(app);
}

static void bluez_discover(App *app) {
    if (!app->bus) return;

    GError *err = NULL;
    GVariant *res = g_dbus_connection_call_sync(app->bus,
                                                "org.bluez",
                                                "/",
                                                "org.freedesktop.DBus.ObjectManager",
                                                "GetManagedObjects",
                                                NULL,
                                                G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
                                                G_DBUS_CALL_FLAGS_NONE,
                                                3000,
                                                NULL,
                                                &err);
    if (!res) {
        if (err) {
            show_toast(app, err->message);
            g_error_free(err);
        }
        return;
    }

    g_clear_pointer(&app->adapter_mac, g_free);
    g_clear_pointer(&app->device_path, g_free);
    g_clear_pointer(&app->device_mac, g_free);
    g_clear_pointer(&app->device_name, g_free);
    g_clear_pointer(&app->ug1_write_path, g_free);
    g_clear_pointer(&app->ug1_notify_path, g_free);
    g_clear_pointer(&app->rcsp_write_path, g_free);
    app->bt_connected = false;

    GVariant *objects = g_variant_get_child_value(res, 0);
    GVariantIter iter;
    const char *obj_path;
    GVariant *ifaces;

    g_variant_iter_init(&iter, objects);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
        GVariant *adapter = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"));
        if (adapter) {
            const char *addr = NULL;
            if (!app->adapter_mac && g_variant_lookup(adapter, "Address", "&s", &addr)) {
                app->adapter_mac = g_strdup(addr);
            }
            g_variant_unref(adapter);
        }

        GVariant *dev = g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE("a{sv}"));
        if (dev && !app->device_path) {
            const char *name = NULL, *addr = NULL;
            gboolean connected = FALSE;
            g_variant_lookup(dev, "Name", "&s", &name);
            g_variant_lookup(dev, "Address", "&s", &addr);
            g_variant_lookup(dev, "Connected", "b", &connected);

            bool match = false;
            if (app->cli_mac && addr && g_ascii_strcasecmp(addr, app->cli_mac) == 0) {
                match = true;
            } else if (!app->cli_mac && name && strstr(name, "Max5c") != NULL) {
                match = true;
            }
            if (match) {
                app->device_path = g_strdup(obj_path);
                app->device_mac = g_strdup(addr ? addr : "");
                app->device_name = g_strdup(name ? name : "UGREEN HiTune Max5c");
                app->bt_connected = connected;
            }
            g_variant_unref(dev);
        }
        g_variant_unref(ifaces);
    }

    if (app->device_path) {
        size_t dlen = strlen(app->device_path);
        g_variant_iter_init(&iter, objects);
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
            if (strncmp(obj_path, app->device_path, dlen) == 0) {
                GVariant *ch = g_variant_lookup_value(ifaces, "org.bluez.GattCharacteristic1", G_VARIANT_TYPE("a{sv}"));
                if (ch) {
                    const char *uuid = NULL;
                    if (g_variant_lookup(ch, "UUID", "&s", &uuid)) {
                        if (g_ascii_strcasecmp(uuid, UUID_UG1_7777) == 0) {
                            g_free(app->ug1_write_path);
                            g_free(app->ug1_notify_path);
                            app->ug1_write_path = g_strdup(obj_path);
                            app->ug1_notify_path = g_strdup(obj_path);
                        } else if (!app->ug1_write_path && g_ascii_strcasecmp(uuid, UUID_UG1_WRITE) == 0) {
                            app->ug1_write_path = g_strdup(obj_path);
                        } else if (!app->ug1_notify_path && g_ascii_strcasecmp(uuid, UUID_UG1_NOTIFY) == 0) {
                            app->ug1_notify_path = g_strdup(obj_path);
                        } else if (g_ascii_strcasecmp(uuid, UUID_RCSP_WRITE) == 0) {
                            app->rcsp_write_path = g_strdup(obj_path);
                        }
                    }
                    g_variant_unref(ch);
                }
            }
            g_variant_unref(ifaces);
        }
    }

    g_variant_unref(objects);
    g_variant_unref(res);

    /* Try RFCOMM ch 1 first (Classic/ACL); on_rfcomm_connect_done falls back to BLE GATT if unavailable */
    if (app->bt_connected) {
        rfcomm_connect_async(app);
    } else if (app->ug1_notify_path) {
        ble_start_notify(app);
    }
}

/* ---- PipeWire helpers via wpctl ---- */
static char *run_cmd_stdout(char *const argv[]) {
    char *out = NULL;
    int status = 0;
    if (g_spawn_sync(NULL, (char **)argv, NULL,
                     G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                     NULL, NULL, &out, NULL, &status, NULL)) {
        if (status == 0 && out) return out;
        g_free(out);
    }
    return NULL;
}

static int parse_node_id_from_line(const char *line) {
    const char *p = line;
    while (*p) {
        if (*p >= '0' && *p <= '9') {
            char *end = NULL;
            long id = strtol(p, &end, 10);
            if (end && *end == '.') return (int)id;
            p = end ? end : p + 1;
        } else {
            p++;
        }
    }
    return -1;
}

static void refresh_pipewire(App *app) {
    app->pw_device_id = -1;
    app->pw_sink_id = -1;
    app->pw_is_default = false;
    app->pw_codec[0] = '\0';
    app->pw_profile[0] = '\0';

    const char *needle = (app->device_name && app->device_name[0]) ? app->device_name : "UGREEN HiTune Max5c";
    char *argv_st[] = { "wpctl", "status", NULL };
    char *out = run_cmd_stdout(argv_st);
    if (!out) return;

    char **lines = g_strsplit(out, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        if (!strstr(lines[i], needle)) continue;
        if (strstr(lines[i], "[bluez5]")) {
            app->pw_device_id = parse_node_id_from_line(lines[i]);
        } else if (strstr(lines[i], "[vol:")) {
            app->pw_sink_id = parse_node_id_from_line(lines[i]);
            if (strchr(lines[i], '*') != NULL) app->pw_is_default = true;
        }
    }
    g_strfreev(lines);
    g_free(out);

    if (app->pw_sink_id <= 0) return;

    char id_buf[16];
    snprintf(id_buf, sizeof(id_buf), "%d", app->pw_sink_id);

    char *argv_vol[] = { "wpctl", "get-volume", id_buf, NULL };
    char *vout = run_cmd_stdout(argv_vol);
    if (vout) {
        double vol = 0.0;
        if (sscanf(vout, "Volume: %lf", &vol) == 1) {
            app->pw_volume = CLAMP(vol, 0.0, 1.0);
        }
        app->pw_muted = (strstr(vout, "MUTED") != NULL);
        g_free(vout);
    }

    char *argv_ins[] = { "wpctl", "inspect", id_buf, NULL };
    char *iout = run_cmd_stdout(argv_ins);
    if (iout) {
        char **ilines = g_strsplit(iout, "\n", -1);
        for (int i = 0; ilines[i]; i++) {
            char *q1, *q2;
            if (strstr(ilines[i], "api.bluez5.codec") && (q1 = strchr(ilines[i], '"')) && (q2 = strchr(q1 + 1, '"'))) {
                size_t l = (size_t)(q2 - q1 - 1);
                if (l >= sizeof(app->pw_codec)) l = sizeof(app->pw_codec) - 1;
                for (size_t k = 0; k < l; k++) app->pw_codec[k] = g_ascii_toupper(q1[1 + k]);
                app->pw_codec[l] = '\0';
            } else if (strstr(ilines[i], "api.bluez5.profile") && (q1 = strchr(ilines[i], '"')) && (q2 = strchr(q1 + 1, '"'))) {
                if (strstr(q1 + 1, "a2dp")) g_strlcpy(app->pw_profile, "A2DP", sizeof(app->pw_profile));
                else if (strstr(q1 + 1, "headset")) g_strlcpy(app->pw_profile, "HFP", sizeof(app->pw_profile));
            }
        }
        g_strfreev(ilines);
        g_free(iout);
    }
}

/* ---- Compact Cairo Headphone Graphic (Dark Mode Tuned) ---- */
static void rounded_rect_path(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (r > w / 2.0) r = w / 2.0;
    if (r > h / 2.0) r = h / 2.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
}

static void draw_headphone_cb(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer user_data) {
    (void)area; (void)user_data;
    cairo_save(cr);
    double scale = fmin(width / 138.0, height / 132.0);
    cairo_translate(cr, (width - 136.0 * scale) / 2.0, (height - 130.0 * scale) / 2.0);
    cairo_scale(cr, scale, scale);

    cairo_save(cr);
    cairo_translate(cr, 68, 124);
    cairo_scale(cr, 42, 6.0);
    cairo_arc(cr, 0, 0, 1, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.35);
    cairo_fill(cr);
    cairo_restore(cr);

    cairo_save(cr);
    cairo_translate(cr, 10, 56);
    cairo_rotate(cr, -8.0 * G_PI / 180.0);
    cairo_pattern_t *shell = cairo_pattern_create_linear(0, 0, 38, 60);
    cairo_pattern_add_color_stop_rgb(shell, 0.0, 0.96, 0.95, 0.92);
    cairo_pattern_add_color_stop_rgb(shell, 0.6, 0.89, 0.87, 0.83);
    cairo_pattern_add_color_stop_rgb(shell, 1.0, 0.78, 0.75, 0.70);
    rounded_rect_path(cr, 0, 0, 38, 60, 19);
    cairo_set_source(cr, shell);
    cairo_fill(cr);
    cairo_pattern_destroy(shell);

    cairo_save(cr);
    cairo_translate(cr, 26, 30);
    cairo_scale(cr, 14, 26);
    cairo_arc(cr, 0, 0, 1, 0, 2 * G_PI);
    cairo_set_source_rgb(cr, 0.86, 0.83, 0.77);
    cairo_fill(cr);
    cairo_restore(cr);

    cairo_save(cr);
    cairo_translate(cr, 27, 30);
    cairo_scale(cr, 7, 16);
    cairo_arc(cr, 0, 0, 1, 0, 2 * G_PI);
    cairo_set_source_rgb(cr, 0.65, 0.61, 0.56);
    cairo_fill(cr);
    cairo_restore(cr);
    cairo_restore(cr);

    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, 24, 66);
    cairo_curve_to(cr, 24, 8, 112, 8, 112, 66);
    cairo_set_source_rgb(cr, 0.78, 0.75, 0.69);
    cairo_set_line_width(cr, 13.0);
    cairo_stroke(cr);

    cairo_pattern_t *band = cairo_pattern_create_linear(22, 8, 114, 66);
    cairo_pattern_add_color_stop_rgb(band, 0.0, 0.96, 0.95, 0.92);
    cairo_pattern_add_color_stop_rgb(band, 0.5, 0.90, 0.88, 0.84);
    cairo_pattern_add_color_stop_rgb(band, 1.0, 0.80, 0.77, 0.72);
    cairo_move_to(cr, 22, 66);
    cairo_curve_to(cr, 22, 2, 114, 2, 114, 66);
    cairo_set_source(cr, band);
    cairo_set_line_width(cr, 12.0);
    cairo_stroke(cr);
    cairo_pattern_destroy(band);

    cairo_pattern_t *gold = cairo_pattern_create_linear(0, 59, 0, 71);
    cairo_pattern_add_color_stop_rgb(gold, 0.0, 0.82, 0.68, 0.58);
    cairo_pattern_add_color_stop_rgb(gold, 1.0, 0.56, 0.43, 0.34);
    rounded_rect_path(cr, 19, 59, 7, 12, 3);
    cairo_set_source(cr, gold);
    cairo_fill(cr);
    rounded_rect_path(cr, 108, 59, 7, 12, 3);
    cairo_fill(cr);
    cairo_pattern_destroy(gold);

    cairo_save(cr);
    cairo_translate(cr, 80, 56);
    cairo_rotate(cr, 8.0 * G_PI / 180.0);

    cairo_save(cr);
    cairo_translate(cr, 14, 31);
    cairo_scale(cr, 16, 28);
    cairo_arc(cr, 0, 0, 1, 0, 2 * G_PI);
    cairo_set_source_rgb(cr, 0.85, 0.82, 0.76);
    cairo_fill(cr);
    cairo_restore(cr);

    cairo_pattern_t *shell2 = cairo_pattern_create_linear(10, 2, 48, 62);
    cairo_pattern_add_color_stop_rgb(shell2, 0.0, 0.98, 0.97, 0.95);
    cairo_pattern_add_color_stop_rgb(shell2, 0.6, 0.90, 0.88, 0.84);
    cairo_pattern_add_color_stop_rgb(shell2, 1.0, 0.78, 0.75, 0.70);
    rounded_rect_path(cr, 10, 2, 38, 60, 19);
    cairo_set_source(cr, shell2);
    cairo_fill(cr);
    cairo_pattern_destroy(shell2);

    rounded_rect_path(cr, 18, 10, 22, 44, 11);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.35);
    cairo_fill(cr);

    cairo_restore(cr);
    cairo_restore(cr);
}

/* ---- Actions & Signal Handlers ---- */
static void on_anc_mode_toggled(GtkToggleButton *btn, gpointer user_data) {
    App *app = user_data;
    if (app->updating_ui || !gtk_toggle_button_get_active(btn)) return;
    AncMode mode = (AncMode)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "anc-mode"));
    app->anc_mode = mode;
    uint8_t val = encode_anc_byte(app->anc_mode, app->anc_depth);
    ug1_send(app, UG1_CMD_ANC, &val, 1);
    update_ui(app);
}

static void on_anc_depth_toggled(GtkToggleButton *btn, gpointer user_data) {
    App *app = user_data;
    if (app->updating_ui || !gtk_toggle_button_get_active(btn)) return;
    AncDepth depth = (AncDepth)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "anc-depth"));
    app->anc_mode = ANC_MODE_ANC;
    app->anc_depth = depth;
    uint8_t val = encode_anc_byte(app->anc_mode, app->anc_depth);
    ug1_send(app, UG1_CMD_ANC, &val, 1);
    update_ui(app);
}

static RemotePeer *find_other_peer(App *app) {
    for (int i = 0; i < 2; i++) {
        if (app->peers[i].present && !app->peers[i].is_this_pc) {
            return &app->peers[i];
        }
    }
    return NULL;
}

static gboolean on_dual_switch_state_set(GtkSwitch *sw, gboolean state, gpointer user_data) {
    App *app = user_data;
    if (app->updating_ui) return FALSE;

    bool ok = false;
    if (state) {
        uint8_t on = 1;
        ok = ug1_send(app, UG1_CMD_DUAL_CONNECT, &on, 1);
        if (ok) {
            app->dual_link = true;
            show_toast(app, "Dual Link enabled");
        }
    } else {
        RemotePeer *other = find_other_peer(app);
        if (app->peer_count >= 2 && other) {
            uint8_t payload[8];
            payload[0] = 0x00;
            payload[1] = other->slot;
            memcpy(payload + 2, other->raw_mac, 6);
            ok = ug1_send(app, UG1_CMD_DUAL_CONNECT, payload, 8);
            if (ok) show_toast(app, "Dual Link disabled (kept this PC)");
        } else {
            uint8_t off = 0;
            ok = ug1_send(app, UG1_CMD_DUAL_CONNECT, &off, 1);
            if (ok) show_toast(app, "Dual Link disabled");
        }
        if (ok) app->dual_link = false;
    }

    if (!ok) {
        app->updating_ui = true;
        gtk_switch_set_active(sw, app->dual_link);
        app->updating_ui = false;
        return TRUE;
    }

    gtk_switch_set_state(sw, state);
    g_timeout_add(550, delayed_query_cb, app);
    return TRUE;
}

static void on_disconnect_peer_clicked(GtkButton *btn, gpointer user_data) {
    App *app = user_data;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "peer-idx"));
    if (idx < 0 || idx > 1 || !app->peers[idx].present) return;

    RemotePeer *peer = &app->peers[idx];
    if (peer->is_this_pc) {
        if (app->bus && app->device_path) {
            g_dbus_connection_call(app->bus, "org.bluez", app->device_path,
                                   "org.bluez.Device1", "DisconnectProfile",
                                   g_variant_new("(s)", UUID_A2DP_SINK),
                                   NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
            show_toast(app, "Disconnecting PC audio...");
            g_timeout_add(900, delayed_query_cb, app);
        }
        return;
    }

    if (app->peer_count >= 2) {
        bool was_dual = app->dual_link;
        uint8_t payload[8];
        payload[0] = 0x00;
        payload[1] = peer->slot;
        memcpy(payload + 2, peer->raw_mac, 6);
        if (ug1_send(app, UG1_CMD_DUAL_CONNECT, payload, 8)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Disconnected %s", peer->name);
            show_toast(app, msg);

            if (was_dual) g_timeout_add(550, reenable_dual_after_disc_cb, app);
            else g_timeout_add(700, delayed_query_cb, app);
        }
    } else {
        if (rcsp_send(app, RCSP_CMD_DISC_CLASSIC, NULL, 0)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Disconnecting %s...", peer->name);
            show_toast(app, msg);
            g_timeout_add(900, delayed_query_cb, app);
        }
    }
}

static void on_connect_a2dp_done(GObject *src, GAsyncResult *res, gpointer user_data) {
    App *app = user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (ret) g_variant_unref(ret);
    if (err) {
        char msg[200];
        snprintf(msg, sizeof(msg), "Connect failed: %s", err->message);
        show_toast(app, msg);
        g_error_free(err);
    } else {
        show_toast(app, "PC audio connected");
        rfcomm_connect_async(app);
    }
    g_timeout_add(900, delayed_query_cb, app);
}

static void on_connect_pc_audio_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    App *app = user_data;
    if (app->pw_sink_id > 0 && !app->pw_is_default) {
        char id_buf[16];
        snprintf(id_buf, sizeof(id_buf), "%d", app->pw_sink_id);
        char *argv[] = { "wpctl", "set-default", id_buf, NULL };
        g_free(run_cmd_stdout(argv));
        refresh_pipewire(app);
        update_ui(app);
        show_toast(app, "Set as default audio output");
        return;
    }

    if (!app->bus || !app->device_path) return;
    show_toast(app, "Connecting PC audio (A2DP)...");
    g_dbus_connection_call(app->bus,
                           "org.bluez",
                           app->device_path,
                           "org.bluez.Device1",
                           "ConnectProfile",
                           g_variant_new("(s)", UUID_A2DP_SINK),
                           NULL,
                           G_DBUS_CALL_FLAGS_NONE,
                           10000,
                           NULL,
                           on_connect_a2dp_done,
                           app);
}

static gboolean apply_volume_debounced(gpointer user_data) {
    App *app = user_data;
    app->vol_debounce_id = 0;
    if (app->pw_sink_id <= 0) return G_SOURCE_REMOVE;

    char id_buf[16], val_buf[16];
    snprintf(id_buf, sizeof(id_buf), "%d", app->pw_sink_id);
    snprintf(val_buf, sizeof(val_buf), "%.2f", app->pw_volume);
    char *argv[] = { "wpctl", "set-volume", id_buf, val_buf, NULL };
    g_free(run_cmd_stdout(argv));
    return G_SOURCE_REMOVE;
}

static void on_volume_changed(GtkRange *range, gpointer user_data) {
    App *app = user_data;
    if (app->updating_ui) return;
    app->pw_volume = gtk_range_get_value(range);
    char txt[16];
    snprintf(txt, sizeof(txt), "%d%%", (int)lround(app->pw_volume * 100.0));
    gtk_label_set_text(GTK_LABEL(app->vol_label), txt);

    if (app->vol_debounce_id) g_source_remove(app->vol_debounce_id);
    app->vol_debounce_id = g_timeout_add(75, apply_volume_debounced, app);
}

static void on_mute_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    App *app = user_data;
    if (app->pw_sink_id <= 0) return;
    char id_buf[16];
    snprintf(id_buf, sizeof(id_buf), "%d", app->pw_sink_id);
    char *argv[] = { "wpctl", "set-mute", id_buf, "toggle", NULL };
    g_free(run_cmd_stdout(argv));
    refresh_pipewire(app);
    update_ui(app);
}

static void on_disconnect_bt_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    App *app = user_data;
    if (!app->bus || !app->device_path) return;
    rfcomm_close(app);
    g_dbus_connection_call(app->bus, "org.bluez", app->device_path,
                           "org.bluez.Device1", "Disconnect",
                           NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
    show_toast(app, "Disconnecting Bluetooth...");
    g_timeout_add(1000, delayed_query_cb, app);
}

static void on_power_reboot_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    App *app = user_data;
    uint8_t flag = 0x00;
    if (rcsp_send(app, RCSP_CMD_REBOOT, &flag, 1)) {
        show_toast(app, "Rebooting headphones...");
    }
}

static void on_power_shutdown_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    App *app = user_data;
    uint8_t flag = 0x01;
    if (rcsp_send(app, RCSP_CMD_REBOOT, &flag, 1)) {
        show_toast(app, "Powering off headphones...");
    }
}

static void on_prompt_lang_toggled(GtkToggleButton *btn, gpointer user_data) {
    App *app = user_data;
    if (app->updating_ui || !gtk_toggle_button_get_active(btn)) return;
    uint8_t lang = (uint8_t)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "lang"));
    app->prompt_lang = lang;
    ug1_send(app, UG1_CMD_PROMPT_LANG, &lang, 1);
}

static void on_prompt_vol_changed(GtkRange *range, gpointer user_data) {
    App *app = user_data;
    if (app->updating_ui) return;
    uint8_t v = (uint8_t)lround(gtk_range_get_value(range));
    if (v < 1) v = 1;
    if (v > 15) v = 15;
    app->prompt_vol = v;
    char txt[16];
    snprintf(txt, sizeof(txt), "%u", v);
    gtk_label_set_text(GTK_LABEL(app->pvol_label), txt);
    ug1_send(app, UG1_CMD_PROMPT_VOL, &v, 1);
}

static void on_refresh_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    App *app = user_data;
    bluez_discover(app);
    refresh_pipewire(app);
    if (has_control_link(app)) query_device_all(app);
    update_ui(app);
    show_toast(app, "Refreshed");
}

static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType state, gpointer user_data) {
    (void)ctrl; (void)keycode; (void)state;
    App *app = user_data;
    if (keyval == GDK_KEY_Escape) {
        gtk_window_close(GTK_WINDOW(app->window));
        return TRUE;
    }
    return FALSE;
}

static gboolean periodic_poll_cb(gpointer user_data) {
    App *app = user_data;
    if (!app->device_path) {
        bluez_discover(app);
    } else if (app->bt_connected && app->rfcomm_fd < 0 && !app->rfcomm_connecting) {
        rfcomm_connect_async(app);
    }
    refresh_pipewire(app);
    update_ui(app);
    return G_SOURCE_CONTINUE;
}

/* ---- Native GTK4 Boxed-List Row Helpers ---- */
static GtkWidget *make_action_row(const char *icon_name, const char *title, const char *subtitle, GtkWidget *suffix) {
    GtkWidget *row = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(box, "pref-row");

    if (icon_name) {
        GtkWidget *img = gtk_image_new_from_icon_name(icon_name);
        gtk_image_set_pixel_size(GTK_IMAGE(img), 20);
        gtk_widget_add_css_class(img, "dim-label");
        gtk_box_append(GTK_BOX(box), img);
    }

    GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(col, TRUE);
    gtk_widget_set_valign(col, GTK_ALIGN_CENTER);

    GtkWidget *t_lbl = gtk_label_new(title);
    gtk_widget_set_halign(t_lbl, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(t_lbl), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(col), t_lbl);

    if (subtitle && subtitle[0]) {
        GtkWidget *s_lbl = gtk_label_new(subtitle);
        gtk_widget_set_halign(s_lbl, GTK_ALIGN_START);
        gtk_label_set_ellipsize(GTK_LABEL(s_lbl), PANGO_ELLIPSIZE_END);
        gtk_widget_add_css_class(s_lbl, "dim-label");
        gtk_widget_add_css_class(s_lbl, "caption");
        gtk_box_append(GTK_BOX(col), s_lbl);
    }

    gtk_box_append(GTK_BOX(box), col);

    if (suffix) {
        gtk_widget_set_valign(suffix, GTK_ALIGN_CENTER);
        gtk_box_append(GTK_BOX(box), suffix);
    }

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
    return row;
}

static void rebuild_devices_listbox(App *app) {
    GtkListBoxRow *row;
    while ((row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(app->devices_listbox), 1)) != NULL) {
        gtk_list_box_remove(GTK_LIST_BOX(app->devices_listbox), GTK_WIDGET(row));
    }

    const char *host = g_get_host_name();

    /* Row 1: This PC */
    {
        const char *sub_txt = "This PC · BLE only";
        if (app->pw_sink_id > 0 && app->pw_is_default) sub_txt = "This PC · Active audio output";
        else if (app->pw_sink_id > 0) sub_txt = "This PC · Audio connected";
        else if (!app->bt_connected) sub_txt = "This PC · Disconnected";

        GtkWidget *suffix = NULL;
        if (app->pw_sink_id > 0 && app->pw_is_default) {
            suffix = gtk_label_new("Active");
            gtk_widget_add_css_class(suffix, "tag-success");
        } else if (app->pw_sink_id > 0) {
            suffix = gtk_button_new_with_label("Use Audio");
            gtk_widget_add_css_class(suffix, "suggested-action");
            g_signal_connect(suffix, "clicked", G_CALLBACK(on_connect_pc_audio_clicked), app);
        } else if (app->device_path) {
            suffix = gtk_button_new_with_label("Connect Audio");
            gtk_widget_add_css_class(suffix, "suggested-action");
            g_signal_connect(suffix, "clicked", G_CALLBACK(on_connect_pc_audio_clicked), app);
        }

        GtkWidget *pc_row = make_action_row("computer-symbolic", host ? host : "This PC", sub_txt, suffix);
        gtk_list_box_append(GTK_LIST_BOX(app->devices_listbox), pc_row);
    }

    /* Row 2+: Remote connected peers from UG1 0x0D */
    for (int i = 0; i < 2; i++) {
        RemotePeer *peer = &app->peers[i];
        if (!peer->present || peer->is_this_pc) continue;

        char sub_buf[64];
        snprintf(sub_buf, sizeof(sub_buf), "Connected · Slot %u", peer->slot);

        GtkWidget *disc_btn = gtk_button_new_with_label("Disconnect");
        gtk_widget_add_css_class(disc_btn, "destructive-action");
        g_object_set_data(G_OBJECT(disc_btn), "peer-idx", GINT_TO_POINTER(i));
        g_signal_connect(disc_btn, "clicked", G_CALLBACK(on_disconnect_peer_clicked), app);

        GtkWidget *peer_row = make_action_row("phone-symbolic",
                                              peer->name[0] ? peer->name : peer->mac_str,
                                              sub_buf,
                                              disc_btn);
        gtk_list_box_append(GTK_LIST_BOX(app->devices_listbox), peer_row);
    }
}

/* ---- Sync state -> GTK widgets ---- */
static void update_ui(App *app) {
    app->updating_ui = true;

    if (app->device_name && app->device_name[0]) {
        gtk_label_set_text(GTK_LABEL(app->hdr_title), app->device_name);
    }

    const char *conn_txt = "Disconnected";
    if (app->rfcomm_fd >= 0 && app->pw_sink_id > 0) conn_txt = "Connected · A2DP";
    else if (app->rfcomm_fd >= 0) conn_txt = "Connected · RFCOMM";
    else if (app->ble_notifying) conn_txt = "Connected · BLE Only";
    else if (app->pw_sink_id > 0) conn_txt = "A2DP (connecting control...)";
    else if (app->bt_connected) conn_txt = "Connecting...";

    char sub[96];
    if (app->fw_version[0]) snprintf(sub, sizeof(sub), "%s · %s", conn_txt, app->fw_version);
    else snprintf(sub, sizeof(sub), "%s", conn_txt);
    gtk_label_set_text(GTK_LABEL(app->hdr_subtitle), sub);

    /* Battery */
    if (app->battery >= 0) {
        gtk_level_bar_set_value(GTK_LEVEL_BAR(app->battery_bar), app->battery / 100.0);
        char bat[16];
        snprintf(bat, sizeof(bat), "%d%%", app->battery);
        gtk_label_set_text(GTK_LABEL(app->battery_label), bat);
    } else {
        gtk_level_bar_set_value(GTK_LEVEL_BAR(app->battery_bar), 0.0);
        gtk_label_set_text(GTK_LABEL(app->battery_label), "--%");
    }

    gtk_label_set_text(GTK_LABEL(app->codec_tag), app->pw_codec[0] ? app->pw_codec : (app->ldac_on ? "LDAC" : "—"));
    gtk_label_set_text(GTK_LABEL(app->profile_tag), app->pw_profile[0] ? app->pw_profile : "No Audio");

    if (app->menu_fw_label) {
        char fwb[96];
        snprintf(fwb, sizeof(fwb), "Firmware: %s (%s)",
                 app->fw_version[0] ? app->fw_version : "unknown",
                 app->rfcomm_fd >= 0 ? "RFCOMM" : (app->ble_notifying ? "BLE" : "offline"));
        gtk_label_set_text(GTK_LABEL(app->menu_fw_label), fwb);
    }

    /* Audio volume */
    bool has_sink = (app->pw_sink_id > 0);
    gtk_widget_set_sensitive(app->vol_scale, has_sink);
    gtk_widget_set_sensitive(app->mute_btn, has_sink);
    gtk_range_set_value(GTK_RANGE(app->vol_scale), app->pw_volume);
    gtk_button_set_icon_name(GTK_BUTTON(app->mute_btn),
                             app->pw_muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic");
    char vtxt[16];
    snprintf(vtxt, sizeof(vtxt), has_sink ? "%d%%" : "--", (int)lround(app->pw_volume * 100.0));
    gtk_label_set_text(GTK_LABEL(app->vol_label), vtxt);

    /* Control sensitivity */
    bool ctrl_ok = has_control_link(app);
    gtk_widget_set_sensitive(app->btn_anc, ctrl_ok);
    gtk_widget_set_sensitive(app->btn_trans, ctrl_ok);
    gtk_widget_set_sensitive(app->btn_off, ctrl_ok);
    gtk_widget_set_sensitive(app->dual_switch, ctrl_ok);

    /* Noise Control */
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->btn_anc), app->anc_mode == ANC_MODE_ANC);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->btn_trans), app->anc_mode == ANC_MODE_TRANSPARENCY);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->btn_off), app->anc_mode == ANC_MODE_OFF);

    gtk_revealer_set_reveal_child(GTK_REVEALER(app->depth_revealer), app->anc_mode == ANC_MODE_ANC);
    for (int i = 0; i < 4; i++) {
        gtk_widget_set_sensitive(app->btn_depth[i], ctrl_ok);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->btn_depth[i]), (int)app->anc_depth == i);
    }

    /* Dual Link switch & devices */
    gtk_switch_set_active(GTK_SWITCH(app->dual_switch), app->dual_link);
    gtk_switch_set_state(GTK_SWITCH(app->dual_switch), app->dual_link);
    rebuild_devices_listbox(app);

    /* Power RCSP buttons only active when BLE RCSP link is open */
    bool rcsp_ok = (app->ble_notifying && app->rcsp_write_path != NULL);
    if (app->btn_power_reboot) gtk_widget_set_sensitive(app->btn_power_reboot, rcsp_ok);
    if (app->btn_power_shut) gtk_widget_set_sensitive(app->btn_power_shut, rcsp_ok);

    /* Popover settings */
    if (app->lang_en_btn && app->lang_zh_btn && app->lang_tone_btn) {
        gtk_widget_set_sensitive(app->lang_en_btn, ctrl_ok);
        gtk_widget_set_sensitive(app->lang_zh_btn, ctrl_ok);
        gtk_widget_set_sensitive(app->lang_tone_btn, ctrl_ok);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->lang_en_btn), app->prompt_lang == 0);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->lang_zh_btn), app->prompt_lang == 1);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->lang_tone_btn), app->prompt_lang == 2);
    }
    if (app->pvol_scale) {
        gtk_widget_set_sensitive(app->pvol_scale, ctrl_ok);
        gtk_range_set_value(GTK_RANGE(app->pvol_scale), app->prompt_vol);
        char pv[16];
        snprintf(pv, sizeof(pv), "%d", app->prompt_vol);
        gtk_label_set_text(GTK_LABEL(app->pvol_label), pv);
    }

    app->updating_ui = false;
}

/* ---- Minimal Native GTK4 HIG CSS (Adwaita Dark boxed-list polish) ---- */
static const char *GTK_HIG_CSS =
    ".section-heading {"
    "  font-weight: 700;"
    "  font-size: 13px;"
    "  margin-top: 6px;"
    "  margin-bottom: 2px;"
    "  margin-left: 2px;"
    "}"
    "list.boxed-list {"
    "  border-radius: 12px;"
    "  border: 1px solid alpha(currentColor, 0.12);"
    "  background-color: alpha(currentColor, 0.045);"
    "}"
    "list.boxed-list > row {"
    "  padding: 0;"
    "  background: transparent;"
    "  border-bottom: 1px solid alpha(currentColor, 0.08);"
    "}"
    "list.boxed-list > row:last-child {"
    "  border-bottom: none;"
    "}"
    ".pref-row {"
    "  padding: 10px 14px;"
    "}"
    ".tag {"
    "  background-color: alpha(currentColor, 0.10);"
    "  border-radius: 6px;"
    "  padding: 2px 8px;"
    "  font-size: 11px;"
    "  font-weight: 700;"
    "}"
    ".tag-success {"
    "  background-color: rgba(46, 194, 126, 0.18);"
    "  color: #57e389;"
    "  border-radius: 999px;"
    "  padding: 3px 10px;"
    "  font-size: 11px;"
    "  font-weight: 700;"
    "}"
    ".numeric {"
    "  font-variant-numeric: tabular-nums;"
    "}"
    ".toast-banner {"
    "  background-color: alpha(currentColor, 0.12);"
    "  border-radius: 8px;"
    "  padding: 6px 12px;"
    "  font-size: 12px;"
    "}";

static GtkWidget *make_section_label(const char *text) {
    GtkWidget *lbl = gtk_label_new(text);
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(lbl, "section-heading");
    return lbl;
}

static GtkWidget *make_boxed_listbox(void) {
    GtkWidget *lb = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(lb), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(lb, "boxed-list");
    return lb;
}

static void on_activate(GtkApplication *gtk_app, gpointer user_data) {
    App *app = user_data;
    if (app->window) {
        gtk_window_present(GTK_WINDOW(app->window));
        return;
    }

    GtkSettings *settings = gtk_settings_get_default();
    if (settings) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(settings), "gtk-interface-color-scheme")) {
            /* GTK 4.20+: GTK_INTERFACE_COLOR_SCHEME_DARK = 2 */
            g_object_set(settings, "gtk-interface-color-scheme", 2, NULL);
        } else {
            g_object_set(settings, "gtk-application-prefer-dark-theme", TRUE, NULL);
        }
    }

    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css, GTK_HIG_CSS);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
                                               GTK_STYLE_PROVIDER(css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    app->window = gtk_application_window_new(gtk_app);
    gtk_window_set_default_size(GTK_WINDOW(app->window), 410, -1);
    gtk_window_set_resizable(GTK_WINDOW(app->window), FALSE);

    GtkEventController *key = gtk_event_controller_key_new();
    g_signal_connect(key, "key-pressed", G_CALLBACK(on_key_pressed), app);
    gtk_widget_add_controller(app->window, key);

    /* ---- NATIVE GTK HEADER BAR ---- */
    GtkWidget *hb = gtk_header_bar_new();
    gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(hb), TRUE);

    GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    app->hdr_title = gtk_label_new("UGREEN HiTune Max5c");
    gtk_widget_add_css_class(app->hdr_title, "title");
    app->hdr_subtitle = gtk_label_new("Connecting...");
    gtk_widget_add_css_class(app->hdr_subtitle, "subtitle");
    gtk_widget_add_css_class(app->hdr_subtitle, "dim-label");
    gtk_box_append(GTK_BOX(title_box), app->hdr_title);
    gtk_box_append(GTK_BOX(title_box), app->hdr_subtitle);
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(hb), title_box);

    GtkWidget *refresh_btn = gtk_button_new_from_icon_name("view-refresh-symbolic");
    gtk_widget_set_tooltip_text(refresh_btn, "Refresh device state");
    g_signal_connect(refresh_btn, "clicked", G_CALLBACK(on_refresh_clicked), app);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), refresh_btn);

    /* Primary Menu */
    GtkWidget *more_btn = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(more_btn), "open-menu-symbolic");
    gtk_widget_set_tooltip_text(more_btn, "Device settings");
    GtkWidget *more_pop = gtk_popover_new();
    GtkWidget *more_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top(more_box, 10);
    gtk_widget_set_margin_bottom(more_box, 10);
    gtk_widget_set_margin_start(more_box, 12);
    gtk_widget_set_margin_end(more_box, 12);

    GtkWidget *lang_lbl = gtk_label_new("Voice Prompt");
    gtk_widget_set_halign(lang_lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(lang_lbl, "caption");
    gtk_widget_add_css_class(lang_lbl, "dim-label");

    GtkWidget *lang_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(lang_row, "linked");
    gtk_box_set_homogeneous(GTK_BOX(lang_row), TRUE);
    app->lang_en_btn = gtk_toggle_button_new_with_label("English");
    app->lang_zh_btn = gtk_toggle_button_new_with_label("Chinese");
    app->lang_tone_btn = gtk_toggle_button_new_with_label("Tone");
    gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(app->lang_zh_btn), GTK_TOGGLE_BUTTON(app->lang_en_btn));
    gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(app->lang_tone_btn), GTK_TOGGLE_BUTTON(app->lang_en_btn));
    g_object_set_data(G_OBJECT(app->lang_en_btn), "lang", GINT_TO_POINTER(0));
    g_object_set_data(G_OBJECT(app->lang_zh_btn), "lang", GINT_TO_POINTER(1));
    g_object_set_data(G_OBJECT(app->lang_tone_btn), "lang", GINT_TO_POINTER(2));
    g_signal_connect(app->lang_en_btn, "toggled", G_CALLBACK(on_prompt_lang_toggled), app);
    g_signal_connect(app->lang_zh_btn, "toggled", G_CALLBACK(on_prompt_lang_toggled), app);
    g_signal_connect(app->lang_tone_btn, "toggled", G_CALLBACK(on_prompt_lang_toggled), app);
    gtk_box_append(GTK_BOX(lang_row), app->lang_en_btn);
    gtk_box_append(GTK_BOX(lang_row), app->lang_zh_btn);
    gtk_box_append(GTK_BOX(lang_row), app->lang_tone_btn);

    GtkWidget *pvol_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *pvol_t = gtk_label_new("Prompt Volume");
    gtk_widget_set_hexpand(pvol_t, TRUE);
    gtk_widget_set_halign(pvol_t, GTK_ALIGN_START);
    gtk_widget_add_css_class(pvol_t, "caption");
    gtk_widget_add_css_class(pvol_t, "dim-label");
    app->pvol_label = gtk_label_new("9");
    gtk_widget_add_css_class(app->pvol_label, "numeric");
    gtk_box_append(GTK_BOX(pvol_hdr), pvol_t);
    gtk_box_append(GTK_BOX(pvol_hdr), app->pvol_label);

    app->pvol_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1, 15, 1);
    gtk_scale_set_draw_value(GTK_SCALE(app->pvol_scale), FALSE);
    gtk_widget_set_size_request(app->pvol_scale, 220, -1);
    g_signal_connect(app->pvol_scale, "value-changed", G_CALLBACK(on_prompt_vol_changed), app);

    app->menu_fw_label = gtk_label_new("Firmware: --");
    gtk_widget_set_halign(app->menu_fw_label, GTK_ALIGN_START);
    gtk_widget_add_css_class(app->menu_fw_label, "caption");
    gtk_widget_add_css_class(app->menu_fw_label, "dim-label");

    gtk_box_append(GTK_BOX(more_box), lang_lbl);
    gtk_box_append(GTK_BOX(more_box), lang_row);
    gtk_box_append(GTK_BOX(more_box), pvol_hdr);
    gtk_box_append(GTK_BOX(more_box), app->pvol_scale);
    gtk_box_append(GTK_BOX(more_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_box_append(GTK_BOX(more_box), app->menu_fw_label);
    gtk_popover_set_child(GTK_POPOVER(more_pop), more_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(more_btn), more_pop);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), more_btn);

    /* Power / Disconnect Menu */
    GtkWidget *pwr_btn = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(pwr_btn), "system-shutdown-symbolic");
    gtk_widget_set_tooltip_text(pwr_btn, "Disconnect / Power");
    GtkWidget *pwr_pop = gtk_popover_new();
    GtkWidget *pwr_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_margin_top(pwr_box, 8);
    gtk_widget_set_margin_bottom(pwr_box, 8);
    gtk_widget_set_margin_start(pwr_box, 8);
    gtk_widget_set_margin_end(pwr_box, 8);

    GtkWidget *b_disc_bt = gtk_button_new_with_label("Disconnect Bluetooth");
    g_signal_connect(b_disc_bt, "clicked", G_CALLBACK(on_disconnect_bt_clicked), app);

    app->btn_power_reboot = gtk_button_new_with_label("Reboot Headphones (BLE)");
    app->btn_power_shut = gtk_button_new_with_label("Power Off Headphones (BLE)");
    gtk_widget_add_css_class(app->btn_power_shut, "destructive-action");
    g_signal_connect(app->btn_power_reboot, "clicked", G_CALLBACK(on_power_reboot_clicked), app);
    g_signal_connect(app->btn_power_shut, "clicked", G_CALLBACK(on_power_shutdown_clicked), app);

    gtk_box_append(GTK_BOX(pwr_box), b_disc_bt);
    gtk_box_append(GTK_BOX(pwr_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_box_append(GTK_BOX(pwr_box), app->btn_power_reboot);
    gtk_box_append(GTK_BOX(pwr_box), app->btn_power_shut);
    gtk_popover_set_child(GTK_POPOVER(pwr_pop), pwr_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(pwr_btn), pwr_pop);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), pwr_btn);

    gtk_window_set_titlebar(GTK_WINDOW(app->window), hb);

    /* ---- MAIN CONTENT ---- */
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(root, 14);
    gtk_widget_set_margin_bottom(root, 16);
    gtk_widget_set_margin_start(root, 16);
    gtk_widget_set_margin_end(root, 16);
    gtk_window_set_child(GTK_WINDOW(app->window), root);

    /* ---- DEVICE OVERVIEW ---- */
    GtkWidget *hero_list = make_boxed_listbox();
    GtkWidget *hero_row = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(hero_row), FALSE);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(hero_row), FALSE);

    GtkWidget *hero_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_widget_add_css_class(hero_box, "pref-row");

    GtkWidget *hp_draw = gtk_drawing_area_new();
    gtk_widget_set_size_request(hp_draw, 64, 64);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(hp_draw), draw_headphone_cb, app, NULL);
    gtk_box_append(GTK_BOX(hero_box), hp_draw);

    GtkWidget *hero_info = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_hexpand(hero_info, TRUE);
    gtk_widget_set_valign(hero_info, GTK_ALIGN_CENTER);

    GtkWidget *bat_top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *bat_title = gtk_label_new("Battery");
    gtk_widget_add_css_class(bat_title, "dim-label");
    gtk_widget_add_css_class(bat_title, "caption");
    gtk_widget_set_hexpand(bat_title, TRUE);
    gtk_widget_set_halign(bat_title, GTK_ALIGN_START);
    app->battery_label = gtk_label_new("--%");
    gtk_widget_add_css_class(app->battery_label, "numeric");
    gtk_box_append(GTK_BOX(bat_top), bat_title);
    gtk_box_append(GTK_BOX(bat_top), app->battery_label);

    app->battery_bar = gtk_level_bar_new_for_interval(0.0, 1.0);
    gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(app->battery_bar), GTK_LEVEL_BAR_OFFSET_LOW, 0.20);
    gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(app->battery_bar), GTK_LEVEL_BAR_OFFSET_HIGH, 0.50);
    gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(app->battery_bar), GTK_LEVEL_BAR_OFFSET_FULL, 1.0);

    GtkWidget *tags_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app->codec_tag = gtk_label_new("—");
    gtk_widget_add_css_class(app->codec_tag, "tag");
    app->profile_tag = gtk_label_new("No Audio");
    gtk_widget_add_css_class(app->profile_tag, "tag");
    gtk_box_append(GTK_BOX(tags_row), app->codec_tag);
    gtk_box_append(GTK_BOX(tags_row), app->profile_tag);

    gtk_box_append(GTK_BOX(hero_info), bat_top);
    gtk_box_append(GTK_BOX(hero_info), app->battery_bar);
    gtk_box_append(GTK_BOX(hero_info), tags_row);
    gtk_box_append(GTK_BOX(hero_box), hero_info);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(hero_row), hero_box);
    gtk_list_box_append(GTK_LIST_BOX(hero_list), hero_row);

    /* Volume row */
    GtkWidget *vol_row_item = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(vol_row_item), FALSE);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(vol_row_item), FALSE);
    GtkWidget *vol_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(vol_box, "pref-row");

    app->mute_btn = gtk_button_new_from_icon_name("audio-volume-high-symbolic");
    gtk_widget_add_css_class(app->mute_btn, "flat");
    gtk_widget_set_tooltip_text(app->mute_btn, "Toggle Mute");
    g_signal_connect(app->mute_btn, "clicked", G_CALLBACK(on_mute_clicked), app);

    app->vol_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 0.01);
    gtk_scale_set_draw_value(GTK_SCALE(app->vol_scale), FALSE);
    gtk_widget_set_hexpand(app->vol_scale, TRUE);
    g_signal_connect(app->vol_scale, "value-changed", G_CALLBACK(on_volume_changed), app);

    app->vol_label = gtk_label_new("--");
    gtk_widget_add_css_class(app->vol_label, "numeric");
    gtk_widget_add_css_class(app->vol_label, "dim-label");
    gtk_widget_set_size_request(app->vol_label, 38, -1);
    gtk_label_set_xalign(GTK_LABEL(app->vol_label), 1.0);

    gtk_box_append(GTK_BOX(vol_box), app->mute_btn);
    gtk_box_append(GTK_BOX(vol_box), app->vol_scale);
    gtk_box_append(GTK_BOX(vol_box), app->vol_label);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(vol_row_item), vol_box);
    gtk_list_box_append(GTK_LIST_BOX(hero_list), vol_row_item);

    gtk_box_append(GTK_BOX(root), hero_list);

    /* ---- SECTION 1: NOISE CONTROL ---- */
    gtk_box_append(GTK_BOX(root), make_section_label("Noise Control"));
    GtkWidget *anc_list = make_boxed_listbox();

    GtkWidget *mode_row = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(mode_row), FALSE);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(mode_row), FALSE);
    GtkWidget *mode_wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(mode_wrap, "pref-row");

    GtkWidget *mode_seg = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(mode_seg, "linked");
    gtk_box_set_homogeneous(GTK_BOX(mode_seg), TRUE);

    app->btn_anc = gtk_toggle_button_new_with_label("Noise Cancelling");
    app->btn_trans = gtk_toggle_button_new_with_label("Transparency");
    app->btn_off = gtk_toggle_button_new_with_label("Off");
    gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(app->btn_trans), GTK_TOGGLE_BUTTON(app->btn_anc));
    gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(app->btn_off), GTK_TOGGLE_BUTTON(app->btn_anc));

    g_object_set_data(G_OBJECT(app->btn_anc), "anc-mode", GINT_TO_POINTER(ANC_MODE_ANC));
    g_object_set_data(G_OBJECT(app->btn_trans), "anc-mode", GINT_TO_POINTER(ANC_MODE_TRANSPARENCY));
    g_object_set_data(G_OBJECT(app->btn_off), "anc-mode", GINT_TO_POINTER(ANC_MODE_OFF));
    g_signal_connect(app->btn_anc, "toggled", G_CALLBACK(on_anc_mode_toggled), app);
    g_signal_connect(app->btn_trans, "toggled", G_CALLBACK(on_anc_mode_toggled), app);
    g_signal_connect(app->btn_off, "toggled", G_CALLBACK(on_anc_mode_toggled), app);

    gtk_box_append(GTK_BOX(mode_seg), app->btn_anc);
    gtk_box_append(GTK_BOX(mode_seg), app->btn_trans);
    gtk_box_append(GTK_BOX(mode_seg), app->btn_off);
    gtk_box_append(GTK_BOX(mode_wrap), mode_seg);

    app->depth_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(app->depth_revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);

    GtkWidget *depth_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_margin_top(depth_box, 10);
    GtkWidget *depth_lbl = gtk_label_new("Cancellation Strength");
    gtk_widget_set_halign(depth_lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(depth_lbl, "caption");
    gtk_widget_add_css_class(depth_lbl, "dim-label");

    GtkWidget *depth_seg = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(depth_seg, "linked");
    gtk_box_set_homogeneous(GTK_BOX(depth_seg), TRUE);
    static const char *depth_labels[4] = { "Adaptive", "Deep", "Medium", "Light" };
    for (int i = 0; i < 4; i++) {
        app->btn_depth[i] = gtk_toggle_button_new_with_label(depth_labels[i]);
        if (i > 0) {
            gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(app->btn_depth[i]), GTK_TOGGLE_BUTTON(app->btn_depth[0]));
        }
        g_object_set_data(G_OBJECT(app->btn_depth[i]), "anc-depth", GINT_TO_POINTER(i));
        g_signal_connect(app->btn_depth[i], "toggled", G_CALLBACK(on_anc_depth_toggled), app);
        gtk_box_append(GTK_BOX(depth_seg), app->btn_depth[i]);
    }
    gtk_box_append(GTK_BOX(depth_box), depth_lbl);
    gtk_box_append(GTK_BOX(depth_box), depth_seg);
    gtk_revealer_set_child(GTK_REVEALER(app->depth_revealer), depth_box);

    gtk_box_append(GTK_BOX(mode_wrap), app->depth_revealer);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(mode_row), mode_wrap);
    gtk_list_box_append(GTK_LIST_BOX(anc_list), mode_row);
    gtk_box_append(GTK_BOX(root), anc_list);

    /* ---- SECTION 2: CONNECTED DEVICES & DUAL LINK ---- */
    gtk_box_append(GTK_BOX(root), make_section_label("Connected Devices"));
    app->devices_listbox = make_boxed_listbox();

    app->dual_switch = gtk_switch_new();
    g_signal_connect(app->dual_switch, "state-set", G_CALLBACK(on_dual_switch_state_set), app);
    GtkWidget *dual_row = make_action_row("network-transmit-receive-symbolic",
                                          "Dual Link",
                                          "Connect to two devices simultaneously",
                                          app->dual_switch);
    gtk_list_box_append(GTK_LIST_BOX(app->devices_listbox), dual_row);
    gtk_box_append(GTK_BOX(root), app->devices_listbox);

    /* ---- STATUS TOAST ---- */
    app->toast_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(app->toast_revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
    app->toast_label = gtk_label_new("");
    gtk_widget_add_css_class(app->toast_label, "toast-banner");
    gtk_revealer_set_child(GTK_REVEALER(app->toast_revealer), app->toast_label);
    gtk_box_append(GTK_BOX(root), app->toast_revealer);

    /* ---- CONNECT BLUEZ & INITIALIZE ---- */
    GError *err = NULL;
    app->bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (app->bus) {
        app->notify_sub_id = g_dbus_connection_signal_subscribe(
            app->bus,
            "org.bluez",
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            NULL,
            NULL,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_dbus_props_changed,
            app,
            NULL);
        bluez_discover(app);
    } else if (err) {
        show_toast(app, err->message);
        g_error_free(err);
    }

    refresh_pipewire(app);
    update_ui(app);

    app->poll_timer_id = g_timeout_add_seconds(5, periodic_poll_cb, app);
    gtk_window_present(GTK_WINDOW(app->window));
}

static void on_shutdown(GApplication *gapp, gpointer user_data) {
    (void)gapp;
    App *app = user_data;
    app->shutting_down = true;
    if (app->poll_timer_id) g_source_remove(app->poll_timer_id);
    if (app->vol_debounce_id) g_source_remove(app->vol_debounce_id);
    if (app->toast_timer_id) g_source_remove(app->toast_timer_id);
    rfcomm_close(app);
    while (app->tx_count > 0) {
        g_clear_pointer(&app->tx_queue[app->tx_head].char_path, g_free);
        app->tx_head = (app->tx_head + 1) % TX_QUEUE_CAP;
        app->tx_count--;
    }
    if (app->bus) {
        if (app->ble_notifying && app->ug1_notify_path) {
            g_dbus_connection_call_sync(app->bus, "org.bluez", app->ug1_notify_path,
                                        "org.bluez.GattCharacteristic1", "StopNotify",
                                        NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
        }
        if (app->notify_sub_id) {
            g_dbus_connection_signal_unsubscribe(app->bus, app->notify_sub_id);
        }
        g_object_unref(app->bus);
    }
    g_free(app->adapter_mac);
    g_free(app->device_path);
    g_free(app->device_mac);
    g_free(app->device_name);
    g_free(app->ug1_write_path);
    g_free(app->ug1_notify_path);
    g_free(app->rcsp_write_path);
    g_free(app->cli_mac);
}

int main(int argc, char **argv) {
    App app;
    memset(&app, 0, sizeof(app));
    app.rfcomm_fd = -1;
    app.battery = -1;
    app.prompt_vol = 9;
    app.pw_device_id = -1;
    app.pw_sink_id = -1;

    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--mac") == 0) {
            app.cli_mac = g_strdup(argv[i + 1]);
            memmove(&argv[i], &argv[i + 2], (size_t)(argc - i - 2) * sizeof(char *));
            argc -= 2;
            break;
        }
    }

    app.gtk_app = gtk_application_new("dev.phamnv.ugreen_max5c", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app.gtk_app, "activate", G_CALLBACK(on_activate), &app);
    g_signal_connect(app.gtk_app, "shutdown", G_CALLBACK(on_shutdown), &app);

    int status = g_application_run(G_APPLICATION(app.gtk_app), argc, argv);
    g_object_unref(app.gtk_app);
    return status;
}
