// The Matter dispatcher never blocks on a gateway handshake, read or write.
// All sockets and DTLS state belong to this task. No wire data is logged.
#include "gateway_worker.h"
#include "gateway_dtls.h"
#include "vault.h"
#include "wifi.h"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

#define SLOTS 16
#define REQUEST_MAX 512
#define RESPONSE_MAX 4096
#define TTL_US 1500000
#define WRITE_WAIT_US 500000

typedef enum { EMPTY, QUEUED, SENT, COMPLETE } state_t;
typedef struct {
    state_t state;
    uint32_t ticket;
    int64_t queued;
    size_t len;
    uint8_t data[RESPONSE_MAX]; // request until its matching response arrives
} slot_t;
typedef struct {
    slot_t slot[SLOTS];
    uint8_t rx[RESPONSE_MAX];
} buffers_t;
typedef struct {
    unsigned connects,open_errors,io_errors,sent,writes,replies,expired,ignored,margin;
} stats_t;

static portMUX_TYPE lock=portMUX_INITIALIZER_UNLOCKED;
static buffers_t *buffers;
static bool enabled,online;
static uint32_t generation,next_ticket;
static stats_t stats;

// Caller holds lock. Invalidate queued, in-flight and completed slots alike.
// Never hand a pre-disconnect sample to a new controller.
static void disconnect_locked(void) {
    online=false;
    if(buffers)for(unsigned i=0;i<SLOTS;i++)buffers->slot[i].state=EMPTY;
}

static void expire_locked(slot_t *s,int64_t now) {
    if(s->state==EMPTY)return;
    const int64_t age=now-s->queued;
    if(age>=TTL_US || (s->state==QUEUED && s->data[1]==3 && age>=WRITE_WAIT_US)){
        s->state=EMPTY;
        stats.expired++;
    }
}

uint32_t lh_hub_submit(unsigned index,const uint8_t *data,size_t len,bool write) {
    // CON, version 1, TKL=8, code GET or PUT. Do not let a caller pass
    // a stale PUT under the longer GET deadline.
    if(index>=SLOTS || !data || len<12 || len>REQUEST_MAX || data[0]!=0x48 ||
       data[1]!=(write?3:1) || !lh_wifi_ready())return 0;
    uint32_t ticket=0;
    portENTER_CRITICAL(&lock);
    if(online){
        slot_t *s=&buffers->slot[index];
        int64_t now=esp_timer_get_time();
        expire_locked(s,now);
        if(s->state==EMPTY){
            if(!++next_ticket)++next_ticket;
            ticket=s->ticket=next_ticket;
            s->queued=now;
            s->len=len;
            memcpy(s->data,data,len);
            s->state=QUEUED;
        }
    }
    portEXIT_CRITICAL(&lock);
    return ticket;
}

int lh_hub_poll(unsigned index,uint32_t ticket,uint8_t *out,size_t cap) {
    if(index>=SLOTS || !ticket || !out)return -1;
    int result=-1;
    portENTER_CRITICAL(&lock);
    if(online){
        slot_t *s=&buffers->slot[index];
        expire_locked(s,esp_timer_get_time());
        if(s->ticket==ticket && s->state!=EMPTY){
            if(s->state==COMPLETE){
                if(s->len<=cap){
                    memcpy(out,s->data,s->len);
                    result=(int)s->len;
                }
                s->state=EMPTY;
            }else result=0;
        }
    }
    portEXIT_CRITICAL(&lock);
    return result;
}

static bool active(uint32_t epoch) {
    portENTER_CRITICAL(&lock);
    bool ok=enabled && generation==epoch;
    portEXIT_CRITICAL(&lock);
    return ok;
}

// Dispatch at most one datagram per slot per iteration. Mark it sent
// before leaving the lock so it cannot be submitted twice, even on errors.
static bool transmit(lh_gateway_dtls_t *client,uint32_t epoch) {
    uint8_t data[REQUEST_MAX];
    for(unsigned i=0;i<SLOTS;i++){
        size_t len=0;
        int64_t deadline=0;
        portENTER_CRITICAL(&lock);
        slot_t *s=&buffers->slot[i];
        expire_locked(s,esp_timer_get_time());
        if(online && epoch==generation && s->state==QUEUED){
            len=s->len;
            deadline=s->queued+(s->data[1]==3?WRITE_WAIT_US:TTL_US);
            memcpy(data,s->data,len);
            s->state=SENT;
        }
        portEXIT_CRITICAL(&lock);
        if(!len)continue;
        if(!lh_wifi_ready() || !active(epoch))return false;
        if(esp_timer_get_time()>=deadline)continue;
        if(lh_gateway_write(client,data,len)!=(int)len)return false;
        portENTER_CRITICAL(&lock);
        stats.sent++;
        if(data[1]==3)stats.writes++;
        portEXIT_CRITICAL(&lock);
    }
    return true;
}

static bool receive_ack(uint32_t epoch,size_t len) {
    bool found=false;
    portENTER_CRITICAL(&lock);
    const uint8_t *rx=buffers->rx;
    if(online && epoch==generation && len>=12 && rx[0]==0x68){
        int64_t now=esp_timer_get_time();
        for(unsigned i=0;i<SLOTS;i++){
            slot_t *s=&buffers->slot[i];
            expire_locked(s,now);
            // Compare message ID and all eight token bytes. Rust validates
            // the response code, options, payload and device ID separately.
            if(s->state!=SENT || memcmp(s->data+2,rx+2,10))continue;
            memcpy(s->data,rx,len);
            s->len=len;
            s->state=COMPLETE;
            stats.replies++;
            found=true;
            break;
        }
    }
    if(!found)stats.ignored++;
    portEXIT_CRITICAL(&lock);
    return found;
}

static void serve(lh_gateway_dtls_t *client,uint32_t epoch) {
    int64_t last_ack=esp_timer_get_time();
    int64_t measure_at=last_ack;
    while(active(epoch) && lh_wifi_ready()){
        if(!transmit(client,epoch))break;
        int n=lh_gateway_read(client,buffers->rx,RESPONSE_MAX,20);
        if(n<0 || n>RESPONSE_MAX)break;
        if(n>0 && receive_ack(epoch,(size_t)n))last_ack=esp_timer_get_time();
        if(esp_timer_get_time()>=measure_at){
            unsigned margin=uxTaskGetStackHighWaterMark(NULL);
            portENTER_CRITICAL(&lock);
            stats.margin=margin;
            portEXIT_CRITICAL(&lock);
            measure_at=esp_timer_get_time()+5000000;
        }
        // One silent lamp must not reset a session with healthy peers.
        // Recreate a silently lost UDP session only if requests are pending.
        if(esp_timer_get_time()-last_ack>=6000000){
            bool pending=false;
            portENTER_CRITICAL(&lock);
            for(unsigned i=0;i<SLOTS;i++)pending|=buffers->slot[i].state==SENT;
            portEXIT_CRITICAL(&lock);
            if(pending)break;
            last_ack=esp_timer_get_time();
        }
    }
}

static void worker(void *arg) {
    (void)arg;
    for(;;){
        portENTER_CRITICAL(&lock);
        buffers_t *retired=NULL;
        uint32_t epoch=generation;
        if(!enabled){
            retired=buffers;
            buffers=NULL;
        }
        portEXIT_CRITICAL(&lock);
        if(retired){
            heap_caps_free(retired);
            vTaskDelete(NULL);
            return;
        }
        lh_gateway_credentials_t cfg={0};
        lh_gateway_dtls_t *client=NULL;
        if(lh_wifi_ready() && lh_gateway_load(&cfg) && active(epoch))
            client=lh_gateway_open(cfg.ip,cfg.identity,cfg.psk);
        lh_wipe(&cfg,sizeof(cfg));
        if(client){
            portENTER_CRITICAL(&lock);
            if(enabled && generation==epoch){
                online=true;
                stats.connects++;
            }
            portEXIT_CRITICAL(&lock);
            serve(client,epoch);
        }
        unsigned margin=uxTaskGetStackHighWaterMark(NULL);
        portENTER_CRITICAL(&lock);
        disconnect_locked();
        stats.margin=margin;
        if(enabled && generation==epoch){
            if(client)stats.io_errors++;
            else stats.open_errors++;
        }
        portEXIT_CRITICAL(&lock);
        lh_gateway_close(client);
        for(unsigned i=0;i<10 && active(epoch);i++)vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool lh_hub_start(void) {
    // Only the managed task calls start/stop. A task closing a session can
    // safely be reused; the epoch rejects its pending handshake and replies.
    portENTER_CRITICAL(&lock);
    bool reuse=buffers!=NULL;
    if(reuse)enabled=true;
    portEXIT_CRITICAL(&lock);
    if(reuse)return true;
    buffers_t *b=heap_caps_calloc(1,sizeof(*b),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!b)return false;
    portENTER_CRITICAL(&lock);
    buffers=b;
    enabled=true;
    portEXIT_CRITICAL(&lock);
    if(xTaskCreate(worker,"hub-dtls",12288,NULL,4,NULL)==pdPASS)return true;
    portENTER_CRITICAL(&lock);
    buffers=NULL;
    enabled=false;
    portEXIT_CRITICAL(&lock);
    heap_caps_free(b);
    return false;
}

void lh_hub_stop(void) {
    portENTER_CRITICAL(&lock);
    enabled=false;
    generation++;
    disconnect_locked();
    portEXIT_CRITICAL(&lock);
}

static int status(int argc,char **argv) {
    (void)argv;
    if(argc!=1)return 1;
    portENTER_CRITICAL(&lock);
    stats_t s=stats;
    bool running=enabled,connected=online;
    portEXIT_CRITICAL(&lock);
    printf("gateway_worker=%d connected=%d connects=%u open_errors=%u io_errors=%u "
           "sent=%u writes=%u replies=%u expired=%u ignored=%u stack_remaining=%u\n",
           running,connected,s.connects,s.open_errors,s.io_errors,s.sent,s.writes,
           s.replies,s.expired,s.ignored,s.margin);
    return 0;
}

void lh_hub_register_console(void) {
    const esp_console_cmd_t cmd={.command="gateway-worker-status",
        .help="Show local gateway worker counters",.func=status};
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}
