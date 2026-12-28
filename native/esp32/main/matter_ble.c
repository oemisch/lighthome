#include "matter_ble.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"
#include "nimble/nimble_port.h"
#include "os/os_mbuf.h"

#define SCAN_MS 3500
#define CONNECT_MS 6000
#define SETUP_MS 20000
#define ATT_MTU_MAX 247
#define FRAME_MAX (ATT_MTU_MAX - 3)
#define RECEIVED_FRAMES 8
#define NO_CONNECTION UINT16_MAX

static const ble_uuid16_t matter_service = BLE_UUID16_INIT(0xfff6);
static const ble_uuid16_t client_configuration = BLE_UUID16_INIT(0x2902);
static const ble_uuid128_t c1_uuid = BLE_UUID128_INIT(
    0x11, 0x9d, 0x9f, 0x42, 0x9c, 0x4f, 0x9f, 0x95,
    0x59, 0x45, 0x3d, 0x26, 0xf5, 0x2e, 0xee, 0x18);
static const ble_uuid128_t c2_uuid = BLE_UUID128_INIT(
    0x12, 0x9d, 0x9f, 0x42, 0x9c, 0x4f, 0x9f, 0x95,
    0x59, 0x45, 0x3d, 0x26, 0xf5, 0x2e, 0xee, 0x18);

struct Filter {
    uint16_t discriminator, vendor, product;
    bool short_discriminator;
};

struct Frame {
    uint16_t length;
    uint8_t bytes[FRAME_MAX];
};

/* Callers never invoke GAP or GATT. The NimBLE host owns all procedures. */
static portMUX_TYPE shared_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    struct Filter filter;
    struct Frame tx, rx[RECEIVED_FRAMES];
    unsigned int rx_start, rx_count;
    int32_t result;
    uint8_t address[6];
    uint16_t mtu;
    bool acquired, stop_requested, initialized, write_pending;
} shared = {.result = LH_MATTER_BLE_FAILED};

enum Phase {
    IDLE, SCANNING, CONNECTING, MTU_EXCHANGE, SERVICES, CHARACTERISTICS,
    DESCRIPTORS, SUBSCRIBING, READY, CLOSING
};

/* These fields are exclusively owned by the NimBLE host task. */
static struct {
    enum Phase phase;
    struct Filter filter;
    ble_addr_t peer;
    uintptr_t generation;
    uint16_t connection, mtu, service_start, service_end, c1, c2, c2_end, cccd;
    bool synced, candidate, ambiguous, write_in_flight;
} central = {.connection = NO_CONNECTION};

static struct ble_npl_event command_event;
static struct ble_npl_callout setup_timeout;

static int gap_event(struct ble_gap_event *event, void *arg);
static void process_command(struct ble_npl_event *event);

static void clear_frames_locked(void)
{
    memset(&shared.tx, 0, sizeof(shared.tx));
    memset(shared.rx, 0, sizeof(shared.rx));
    shared.rx_start = 0;
    shared.rx_count = 0;
    shared.write_pending = false;
}

static void release_attempt(void)
{
    central.phase = IDLE;
    central.connection = NO_CONNECTION;
    central.write_in_flight = false;
    portENTER_CRITICAL(&shared_lock);
    shared.acquired = false;
    shared.stop_requested = false;
    portEXIT_CRITICAL(&shared_lock);
}

static bool disconnect(void)
{
    int result = ble_gap_terminate(central.connection, BLE_ERR_REM_USER_CONN_TERM);
    if (result == BLE_HS_ENOTCONN) return false;
    if (result != 0 && result != BLE_HS_EALREADY) ble_hs_sched_reset(result);
    return true;
}

static void end_attempt(int32_t result)
{
    if (central.phase == CLOSING) return;
    enum Phase previous = central.phase;
    central.phase = CLOSING;
    ble_npl_callout_stop(&setup_timeout);

    portENTER_CRITICAL(&shared_lock);
    shared.result = result;
    clear_frames_locked();
    portEXIT_CRITICAL(&shared_lock);

    if (previous == SCANNING && ble_gap_disc_active()) {
        int rc = ble_gap_disc_cancel();
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ble_hs_sched_reset(rc);
            return;
        }
    }
    if (central.connection != NO_CONNECTION && disconnect()) {
        /* The disconnect event or host reset owns release. */
        return;
    }
    if (previous == CONNECTING && ble_gap_conn_active()) {
        int rc = ble_gap_conn_cancel();
        if (rc != BLE_HS_EALREADY) {
            if (rc != 0) ble_hs_sched_reset(rc);
            /* A cancelled connection still reports its result. */
            return;
        }
    }
    release_attempt();
}

static bool current_callback(uint16_t connection, void *arg)
{
    return (uintptr_t)arg == central.generation && connection == central.connection &&
           central.phase != CLOSING;
}

static void setup_expired(struct ble_npl_event *event)
{
    (void)event;
    if (central.phase != READY && central.phase != IDLE) {
        end_attempt(LH_MATTER_BLE_FAILED);
    }
}

/* Read exact length-bounded 16-bit service-data fields. Match their contents in Rust. */
static bool matching_advertisement(const struct ble_gap_disc_desc *disc)
{
    if (disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_ADV_IND &&
        disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP) return false;
    if (!disc->data) return false;

    const uint8_t *data = disc->data;
    size_t left = disc->length_data;
    bool matched = false;
    while (left != 0) {
        size_t length = *data++;
        --left;
        if (length == 0) break;
        if (length > left) return false;
        if (length >= 3 && data[0] == 0x16 && data[1] == 0xf6 && data[2] == 0xff) {
            if (matched || !lh_matter_ble_matches(
                    data + 3, length - 3, central.filter.discriminator,
                    central.filter.short_discriminator, central.filter.vendor,
                    central.filter.product)) return false;
            matched = true;
        }
        data += length;
        left -= length;
    }
    return matched;
}

static int subscription_complete(uint16_t connection, const struct ble_gatt_error *error,
                                 struct ble_gatt_attr *attribute, void *arg)
{
    (void)attribute;
    if (!current_callback(connection, arg) || central.phase != SUBSCRIBING) return 0;
    if (error->status != 0) {
        end_attempt(LH_MATTER_BLE_FAILED);
        return 0;
    }

    ble_npl_callout_stop(&setup_timeout);
    central.phase = READY;
    portENTER_CRITICAL(&shared_lock);
    shared.result = 1;
    shared.mtu = central.mtu;
    memcpy(shared.address, central.peer.val, sizeof(shared.address));
    portEXIT_CRITICAL(&shared_lock);
    return 0;
}

static int descriptor_discovered(uint16_t connection, const struct ble_gatt_error *error,
                                 uint16_t value_handle, const struct ble_gatt_dsc *descriptor,
                                 void *arg)
{
    if (!current_callback(connection, arg) || central.phase != DESCRIPTORS) return 0;
    if (error->status == 0 && descriptor) {
        if (ble_uuid_cmp(&descriptor->uuid.u, &client_configuration.u) == 0) {
            if (central.cccd || value_handle != central.c2 || descriptor->handle <= central.c2 ||
                descriptor->handle > central.c2_end) {
                end_attempt(LH_MATTER_BLE_FAILED);
                return BLE_HS_EDONE;
            }
            central.cccd = descriptor->handle;
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE && central.cccd) {
        static const uint8_t indicate[] = {2, 0};
        central.phase = SUBSCRIBING;
        if (ble_gattc_write_flat(connection, central.cccd, indicate, sizeof(indicate),
                                 subscription_complete, arg) == 0) return 0;
    }
    end_attempt(LH_MATTER_BLE_FAILED);
    return 0;
}

static int characteristic_discovered(uint16_t connection, const struct ble_gatt_error *error,
                                     const struct ble_gatt_chr *characteristic, void *arg)
{
    if (!current_callback(connection, arg) || central.phase != CHARACTERISTICS) return 0;
    if (error->status == 0 && characteristic) {
        if (central.c2 && characteristic->def_handle > central.c2 &&
            characteristic->def_handle - 1 < central.c2_end) {
            central.c2_end = characteristic->def_handle - 1;
        }
        if (ble_uuid_cmp(&characteristic->uuid.u, &c1_uuid.u) == 0) {
            if (central.c1 || !(characteristic->properties & BLE_GATT_CHR_PROP_WRITE)) goto invalid;
            central.c1 = characteristic->val_handle;
        } else if (ble_uuid_cmp(&characteristic->uuid.u, &c2_uuid.u) == 0) {
            if (central.c2 || !(characteristic->properties & BLE_GATT_CHR_PROP_INDICATE)) goto invalid;
            central.c2 = characteristic->val_handle;
            central.c2_end = central.service_end;
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE && central.c1 && central.c2 && central.c2 < central.c2_end) {
        central.phase = DESCRIPTORS;
        if (ble_gattc_disc_all_dscs(connection, central.c2, central.c2_end,
                                   descriptor_discovered, arg) == 0) return 0;
    }

invalid:
    end_attempt(LH_MATTER_BLE_FAILED);
    return BLE_HS_EDONE;
}

static int service_discovered(uint16_t connection, const struct ble_gatt_error *error,
                              const struct ble_gatt_svc *service, void *arg)
{
    if (!current_callback(connection, arg) || central.phase != SERVICES) return 0;
    if (error->status == 0 && service) {
        if (!central.service_start && service->start_handle &&
            service->start_handle < service->end_handle) {
            central.service_start = service->start_handle;
            central.service_end = service->end_handle;
            return 0;
        }
    } else if (error->status == BLE_HS_EDONE && central.service_start) {
        central.phase = CHARACTERISTICS;
        if (ble_gattc_disc_all_chrs(connection, central.service_start, central.service_end,
                                   characteristic_discovered, arg) == 0) return 0;
    }
    end_attempt(LH_MATTER_BLE_FAILED);
    return BLE_HS_EDONE;
}

static int mtu_exchanged(uint16_t connection, const struct ble_gatt_error *error,
                         uint16_t mtu, void *arg)
{
    (void)error;
    (void)mtu;
    if (!current_callback(connection, arg) || central.phase != MTU_EXCHANGE) return 0;
    /* ATT remains usable at the actual negotiated MTU if exchange is declined. */
    central.mtu = ble_att_mtu(connection);
    if (central.mtu < BLE_ATT_MTU_DFLT) {
        end_attempt(LH_MATTER_BLE_FAILED);
        return 0;
    }
    if (central.mtu > ATT_MTU_MAX) central.mtu = ATT_MTU_MAX;
    central.phase = SERVICES;
    if (ble_gattc_disc_svc_by_uuid(connection, &matter_service.u, service_discovered, arg) != 0) {
        end_attempt(LH_MATTER_BLE_FAILED);
    }
    return 0;
}

static void receive_indication(struct ble_gap_event *event)
{
    if (central.phase != READY || event->notify_rx.conn_handle != central.connection ||
        event->notify_rx.attr_handle != central.c2 || !event->notify_rx.indication) return;

    struct os_mbuf *packet = event->notify_rx.om;
    struct Frame frame = {0};
    if (!packet || !OS_MBUF_PKTLEN(packet) || OS_MBUF_PKTLEN(packet) > central.mtu - 3 ||
        ble_hs_mbuf_to_flat(packet, frame.bytes, sizeof(frame.bytes), &frame.length) != 0) {
        end_attempt(LH_MATTER_BLE_FAILED);
        return;
    }

    portENTER_CRITICAL(&shared_lock);
    bool overflow = shared.rx_count == RECEIVED_FRAMES;
    if (!overflow) {
        unsigned int next = (shared.rx_start + shared.rx_count) % RECEIVED_FRAMES;
        shared.rx[next] = frame;
        shared.rx_count++;
    }
    portEXIT_CRITICAL(&shared_lock);
    if (overflow) end_attempt(LH_MATTER_BLE_FAILED);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    if ((uintptr_t)arg != central.generation) {
        if (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status == 0) {
            (void)ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }

    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        if (central.phase != SCANNING || !matching_advertisement(&event->disc)) break;
        if (!central.candidate) {
            central.peer = event->disc.addr;
            central.candidate = true;
        } else if (central.peer.type != event->disc.addr.type ||
                   memcmp(central.peer.val, event->disc.addr.val, sizeof(central.peer.val))) {
            central.ambiguous = true;
        }
        break;

    case BLE_GAP_EVENT_DISC_COMPLETE:
        if (central.phase != SCANNING) break;
        if (event->disc_complete.reason != 0) {
            end_attempt(LH_MATTER_BLE_FAILED);
        } else if (!central.candidate || central.ambiguous) {
            end_attempt(central.ambiguous ? LH_MATTER_BLE_AMBIGUOUS : LH_MATTER_BLE_NO_PEER);
        } else {
            uint8_t own_type;
            central.phase = CONNECTING;
            if (ble_hs_id_infer_auto(0, &own_type) != 0 ||
                ble_gap_connect(own_type, &central.peer, CONNECT_MS, NULL, gap_event, arg) != 0) {
                end_attempt(LH_MATTER_BLE_FAILED);
            }
        }
        break;

    case BLE_GAP_EVENT_CONNECT:
        if (central.phase == CLOSING) {
            if (event->connect.status == 0) {
                central.connection = event->connect.conn_handle;
                if (!disconnect()) release_attempt();
            } else {
                release_attempt();
            }
            break;
        }
        if (central.phase != CONNECTING) {
            if (event->connect.status == 0) {
                (void)ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
            break;
        }
        if (event->connect.status != 0) {
            end_attempt(LH_MATTER_BLE_FAILED);
            break;
        }
        central.connection = event->connect.conn_handle;
        central.phase = MTU_EXCHANGE;
        if (ble_gattc_exchange_mtu(central.connection, mtu_exchanged, arg) != 0) {
            (void)mtu_exchanged(central.connection, NULL, 0, arg);
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        if (event->disconnect.conn.conn_handle != central.connection) break;
        central.connection = NO_CONNECTION;
        if (central.phase == CLOSING) release_attempt();
        else end_attempt(LH_MATTER_BLE_FAILED);
        break;

    case BLE_GAP_EVENT_NOTIFY_RX:
        receive_indication(event);
        break;

    default:
        break;
    }
    return 0;
}

static int write_complete(uint16_t connection, const struct ble_gatt_error *error,
                          struct ble_gatt_attr *attribute, void *arg)
{
    (void)attribute;
    if (!current_callback(connection, arg) || central.phase != READY) return 0;
    central.write_in_flight = false;
    if (error->status != 0) {
        end_attempt(LH_MATTER_BLE_FAILED);
    } else {
        portENTER_CRITICAL(&shared_lock);
        shared.write_pending = false;
        portEXIT_CRITICAL(&shared_lock);
    }
    return 0;
}

static void process_command(struct ble_npl_event *event)
{
    (void)event;
    struct Frame outgoing = {0};
    portENTER_CRITICAL(&shared_lock);
    bool acquired = shared.acquired;
    bool stop = shared.stop_requested;
    if (central.phase == IDLE && acquired) central.filter = shared.filter;
    if (central.phase == READY && !stop && shared.write_pending && !central.write_in_flight) {
        outgoing = shared.tx;
    }
    portEXIT_CRITICAL(&shared_lock);

    if (!acquired) return;
    if (stop) {
        end_attempt(LH_MATTER_BLE_FAILED);
        return;
    }
    if (central.phase == IDLE && central.synced) {
        if (++central.generation == 0) ++central.generation;
        central.candidate = central.ambiguous = false;
        central.service_start = central.service_end = central.c1 = central.c2 = central.c2_end =
            central.cccd = 0;
        central.phase = SCANNING;
        uint8_t own_type;
        const struct ble_gap_disc_params params = {.passive = 0};
        if (ble_hs_id_infer_auto(0, &own_type) != 0 ||
            ble_npl_callout_reset(&setup_timeout, ble_npl_time_ms_to_ticks32(SETUP_MS)) != 0 ||
            ble_gap_disc(own_type, SCAN_MS, &params, gap_event, (void *)central.generation) != 0) {
            end_attempt(LH_MATTER_BLE_FAILED);
        }
    } else if (outgoing.length) {
        central.write_in_flight = true;
        if (ble_gattc_write_flat(central.connection, central.c1, outgoing.bytes, outgoing.length,
                                 write_complete, (void *)central.generation) != 0) {
            end_attempt(LH_MATTER_BLE_FAILED);
        }
    }
}

static void host_synchronized(void)
{
    central.synced = true;
    process_command(NULL);
}

static void host_reset(int reason)
{
    (void)reason;
    central.synced = false;
    central.connection = NO_CONNECTION;
    if (central.phase == IDLE) return;
    if (central.phase != CLOSING) {
        ble_npl_callout_stop(&setup_timeout);
        portENTER_CRITICAL(&shared_lock);
        shared.result = LH_MATTER_BLE_FAILED;
        clear_frames_locked();
        portEXIT_CRITICAL(&shared_lock);
    }
    release_attempt();
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    vTaskDelete(NULL);
}

static bool init_host(void)
{
    if (nimble_port_init() != 0) return false;
    ble_npl_event_init(&command_event, process_command, NULL);
    if (ble_npl_callout_init(&setup_timeout, nimble_port_get_dflt_eventq(), setup_expired, NULL) == 0) {
        ble_hs_cfg.sync_cb = host_synchronized;
        ble_hs_cfg.reset_cb = host_reset;
        if (ble_att_set_preferred_mtu(ATT_MTU_MAX) == 0 &&
            xTaskCreate(host_task, "lighthome_ble", CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE,
                        NULL, configMAX_PRIORITIES - 4, NULL) == pdPASS) return true;
        ble_npl_callout_deinit(&setup_timeout);
    }
    ble_npl_event_deinit(&command_event);
    (void)nimble_port_deinit();
    return false;
}

int32_t lh_matter_ble_start(uint16_t discriminator, bool short_discriminator,
                            uint16_t vendor_id, uint16_t product_id)
{
    if (discriminator > (short_discriminator ? 15 : 4095)) return LH_MATTER_BLE_INVALID;

    portENTER_CRITICAL(&shared_lock);
    if (shared.acquired) {
        portEXIT_CRITICAL(&shared_lock);
        return LH_MATTER_BLE_BUSY;
    }
    shared.acquired = true;
    shared.stop_requested = false;
    shared.result = 0;
    clear_frames_locked();
    shared.filter = (struct Filter){discriminator, vendor_id, product_id, short_discriminator};
    bool initialized = shared.initialized;
    portEXIT_CRITICAL(&shared_lock);

    if (!initialized) {
        bool ok = init_host();
        portENTER_CRITICAL(&shared_lock);
        shared.initialized = ok;
        if (!ok) {
            shared.acquired = false;
            shared.result = LH_MATTER_BLE_FAILED;
        }
        portEXIT_CRITICAL(&shared_lock);
        if (!ok) return LH_MATTER_BLE_FAILED;
    }
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &command_event);
    return 0;
}

int32_t lh_matter_ble_poll(uint8_t address[6], uint16_t *mtu)
{
    if (!address || !mtu) return LH_MATTER_BLE_INVALID;
    portENTER_CRITICAL(&shared_lock);
    int32_t result = shared.stop_requested ? LH_MATTER_BLE_FAILED : shared.result;
    if (result == 1) {
        memcpy(address, shared.address, sizeof(shared.address));
        *mtu = shared.mtu;
    }
    portEXIT_CRITICAL(&shared_lock);
    return result;
}

int32_t lh_matter_ble_can_send(void)
{
    portENTER_CRITICAL(&shared_lock);
    int32_t result = shared.stop_requested ? LH_MATTER_BLE_FAILED : shared.result;
    if (result == 1 && shared.write_pending) result = 0;
    portEXIT_CRITICAL(&shared_lock);
    return result;
}

int32_t lh_matter_ble_send(const uint8_t *data, size_t length)
{
    if (!data || !length || length > FRAME_MAX) return LH_MATTER_BLE_INVALID;
    portENTER_CRITICAL(&shared_lock);
    int32_t result = 0;
    if (shared.result != 1 || shared.stop_requested) result = LH_MATTER_BLE_FAILED;
    else if (shared.write_pending) result = LH_MATTER_BLE_BUSY;
    else if (length > (size_t)(shared.mtu - 3)) result = LH_MATTER_BLE_INVALID;
    else {
        memcpy(shared.tx.bytes, data, length);
        shared.tx.length = (uint16_t)length;
        shared.write_pending = true;
    }
    portEXIT_CRITICAL(&shared_lock);
    if (result == 0) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &command_event);
    return result;
}

int32_t lh_matter_ble_receive(uint8_t *data, size_t cap)
{
    if (!data) return LH_MATTER_BLE_INVALID;
    portENTER_CRITICAL(&shared_lock);
    int32_t result = 0;
    if (shared.result != 1 || shared.stop_requested) result = LH_MATTER_BLE_FAILED;
    else if (shared.rx_count) {
        struct Frame *frame = &shared.rx[shared.rx_start];
        if (cap < frame->length) {
            result = LH_MATTER_BLE_INVALID;
        } else {
            result = frame->length;
            memcpy(data, frame->bytes, frame->length);
            memset(frame, 0, sizeof(*frame));
            shared.rx_start = (shared.rx_start + 1) % RECEIVED_FRAMES;
            shared.rx_count--;
        }
    }
    portEXIT_CRITICAL(&shared_lock);
    return result;
}

void lh_matter_ble_stop(void)
{
    portENTER_CRITICAL(&shared_lock);
    bool queued = shared.acquired && shared.initialized;
    if (shared.acquired) shared.stop_requested = true;
    portEXIT_CRITICAL(&shared_lock);
    if (queued) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &command_event);
}
