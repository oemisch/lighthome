#pragma once
#include "motion_frame.h"
#include "esp_zigbee_secur.h"
#include "mbedtls/ccm.h"

// Fixed RAM, never enable promiscuous mode or change the channel. The
// radio hook only copies the selected sender and one router control frame.
// All SDK work, verification and formatting run later in the admin task.
typedef struct { uint8_t bytes[128]; } air_packet_t;
static atomic_bool air_enabled;
static portMUX_TYPE air_lock=portMUX_INITIALIZER_UNLOCKED;
static struct {
    int64_t until;
    uint16_t pan,child,lamp,frames,controls,dropped;
    uint8_t queued;
    air_packet_t packets[8],control;
} air;
static struct {
    lh_motion_air_t result;
    lh_motion_header_t header;
    uint16_t valid,verified_controls;
    bool installed;
} air_stats;

static bool IRAM_ATTR motion_mac(const uint8_t *frame,const esp_ieee802154_frame_info_t *info){
    (void)info;
    if(!atomic_load_explicit(&air_enabled,memory_order_relaxed))return false;
    portENTER_CRITICAL_SAFE(&air_lock);
    uint16_t src=0;
    if(esp_timer_get_time()>=air.until){
        atomic_store_explicit(&air_enabled,false,memory_order_relaxed);
        air.queued=0;
        memset(air.packets,0,sizeof(air.packets));
        memset(&air.control,0,sizeof(air.control));
    }else if(lh_motion_mac(frame,air.pan,&src)){
        air_packet_t *p=NULL;
        if(src==air.child){
            if(air.frames<UINT16_MAX)air.frames++;
            if(air.queued<8)p=&air.packets[air.queued++];
            else if(air.dropped<UINT16_MAX)air.dropped++;
        }else if(src==air.lamp){
            if(air.controls<UINT16_MAX)air.controls++;
            if(!air.control.bytes[0])p=&air.control;
        }
        if(p)memcpy(p->bytes,frame,frame[0]+1);
    }
    portEXIT_CRITICAL_SAFE(&air_lock);
    return false;
}

static void air_install(void){
    air_stats.installed=esp_zb_mac_raw_frame_handler_register(motion_mac)==ESP_OK;
}

static void air_stop(void){
    portENTER_CRITICAL_SAFE(&air_lock);
    atomic_store_explicit(&air_enabled,false,memory_order_relaxed);
    memset(&air,0,sizeof(air));
    portEXIT_CRITICAL_SAFE(&air_lock);
}

static bool air_start(uint16_t lamp){
    if(!air_stats.installed || !motion.child || !lamp || lamp>=0xfff8 || lamp==motion.child)return false;
    const uint16_t pan=esp_zb_get_pan_id();
    air_stats.result=(lh_motion_air_t){0};
    air_stats.header=(lh_motion_header_t){0};
    air_stats.valid=air_stats.verified_controls=0;
    portENTER_CRITICAL_SAFE(&air_lock);
    air.pan=pan;
    air.child=motion.child;
    air.lamp=lamp;
    air.until=motion.until;
    atomic_store_explicit(&air_enabled,true,memory_order_relaxed);
    portEXIT_CRITICAL_SAFE(&air_lock);
    return true;
}

static bool air_verify(mbedtls_ccm_context *ccm,air_packet_t *packet,bool control){
    uint8_t *f=packet->bytes;
    uint16_t src;
    if(!lh_motion_mac(f,air.pan,&src) || src!=(control?air.lamp:air.child))return false;
    uint8_t lamp[8];
    for(unsigned i=0;i<8;i++)lamp[i]=motion.wire[32-i];
    uint8_t *nwk=f+10;
    size_t len=f[0]-11;
    size_t off=lh_motion_aux(nwk,len,control?lamp:motion.source);
    if(!off)return false;
    uint8_t *aux=nwk+off;
    // The security source is the transmitting hop. Only accept our
    // selected parent forwarding for the child, or the child itself.
    uint16_t hop=lh_frame_u16(f+8);
    if(!((hop==air.lamp && !memcmp(aux+5,lamp,8)) ||
         (!control && hop==air.child && !memcmp(aux+5,motion.source,8))))return false;
    uint8_t nonce[13],plain[128];
    memcpy(nonce,aux+5,8);
    memcpy(nonce+8,aux+1,4);
    // Zigbee omits the fixed security level on the wire.
    nonce[12]=aux[0]=0x2d;
    size_t aad=off+14,n=len-aad-4;
    int rc=mbedtls_ccm_auth_decrypt(ccm,n,nonce,sizeof(nonce),nwk,aad,nwk+aad,plain,nwk+len-4,4);
    if(!rc && !control)lh_motion_header(&air_stats.header,plain,n,lh_frame_u16(nwk+2));
    if(!rc && !control)lh_motion_aps(&air_stats.result,plain,n,motion.wire[24],lh_frame_u16(nwk+2));
    lh_wipe(plain,sizeof(plain));
    return rc==0;
}

static bool air_read(char out[200]){
    if(air.child!=motion.child || air.until!=motion.until || air.pan!=esp_zb_get_pan_id())return false;
    uint8_t key[16]={0};
    mbedtls_ccm_context ccm;
    mbedtls_ccm_init(&ccm);
    bool ok=esp_zb_secur_primary_network_key_get(key)==ESP_OK &&
        !mbedtls_ccm_setkey(&ccm,MBEDTLS_CIPHER_ID_AES,key,128);
    lh_wipe(key,sizeof(key));
    if(!ok){mbedtls_ccm_free(&ccm);return false;}
    for(unsigned i=0;i<9;i++){
        air_packet_t packet={0};
        portENTER_CRITICAL_SAFE(&air_lock);
        if(!i){packet=air.control;air.control.bytes[0]=0;}
        else if(air.queued){
            packet=air.packets[0];
            air.queued--;
            memmove(air.packets,air.packets+1,air.queued*sizeof(packet));
            memset(&air.packets[air.queued],0,sizeof(packet));
        }
        portEXIT_CRITICAL_SAFE(&air_lock);
        if(i && !packet.bytes[0])break;
        if(packet.bytes[0] && air_verify(&ccm,&packet,!i)){
            uint16_t *value=i?&air_stats.valid:&air_stats.verified_controls;
            if(*value<UINT16_MAX)(*value)++;
        }
        lh_wipe(&packet,sizeof(packet));
    }
    mbedtls_ccm_free(&ccm);
    portENTER_CRITICAL_SAFE(&air_lock);
    unsigned frames=air.frames,controls=air.controls,dropped=air.dropped;
    portEXIT_CRITICAL_SAFE(&air_lock);
    lh_motion_air_t *r=&air_stats.result;
    int n=snprintf(out,200,"\"frames\":%u,\"valid\":%u,\"controls\":%u,\"verified\":%u,\"dropped\":%u,"
        "\"count\":%u,\"group\":%u,\"ctrl\":%u,\"ontime\":%u,\"ambiguous\":%s",
        frames,air_stats.valid,controls,air_stats.verified_controls,dropped,r->count,r->group,
        r->ctrl,r->ontime,r->ambiguous?"true":"false");
    return n>0 && n<200;
}


static bool air_header(char out[200]){
    if(air.child!=motion.child || air.until!=motion.until || air.pan!=esp_zb_get_pan_id())return false;
    const lh_motion_header_t *h=&air_stats.header;
    int n=snprintf(out,200,"\"aps\":%u,\"len\":%u,\"destination\":%u,\"group\":%u,\"cluster\":%u,"
        "\"profile\":%u,\"source\":%u,\"flags\":%u,\"command\":%u,\"valid\":%u",
        h->aps,h->len,h->destination,h->group,h->cluster,h->profile,h->source,h->flags,h->command,air_stats.valid);
    return n>0 && n<200;
}
