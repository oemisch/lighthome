#include "admin.h"
#include "homekit.h"
#ifdef LIGHTHOME_HAP
#include "esp_heap_caps.h"
#include "esp_psram.h"
#endif
#include "sdkconfig.h"
#ifndef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
void lh_admin_start(void) {}
bool lh_admin_pending(void){return false;}
void lh_scroll_metric(_Bool hub,unsigned phase,unsigned ms) {}
#else
#include "config.h"
#ifdef LIGHTHOME_PHONE_POWER
#include "phone_power.h"
#endif
#include "dcl.h"
#include "radio_log.h"
#include "vault.h"
#include "wifi.h"
#include "zigbee.h"
#include "binding_admin.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/sha256.h"
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>

// Two transports, four phases. No node IDs or event contents retained.
typedef struct {unsigned count,last,peak; uint64_t sum;} timing_t;
static timing_t metrics[8];
static portMUX_TYPE metrics_lock=portMUX_INITIALIZER_UNLOCKED;
void lh_scroll_metric(bool hub,unsigned phase,unsigned ms){
    if(phase>=4)return;
    timing_t *m=metrics+(hub?4:0)+phase;
    portENTER_CRITICAL(&metrics_lock);
    if(m->count<UINT32_MAX){
        m->count++; m->sum+=ms; m->last=ms;
        if(ms>m->peak)m->peak=ms;
    }
    portEXIT_CRITICAL(&metrics_lock);
}

// One authenticated request per connection. Never interpret console commands.
typedef struct {
    int fd;
    int64_t until;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config cfg;
} client_t;
static const esp_partition_t *staged;
static uint8_t staged_hash[32];
bool lh_admin_pending(void) {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(),&state)==ESP_OK &&
           state==ESP_OTA_IMG_PENDING_VERIFY;
}
static void rollback(void *arg) {
    if(lh_admin_pending()) esp_restart();
}
static int rng(void *ctx,unsigned char *out,size_t n) {
    if(!lh_wifi_ready()) return MBEDTLS_ERR_SSL_NO_RNG;
    esp_fill_random(out,n);
    return 0;
}
static int transmit(void *ctx,const unsigned char *p,size_t n) {
    client_t *c=ctx;
    if(esp_timer_get_time()>=c->until)return MBEDTLS_ERR_SSL_TIMEOUT;
    int r=send(c->fd,p,n,0);
    return r>0?r:MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}
static int receive(void *ctx,unsigned char *p,size_t n) {
    client_t *c=ctx;
    if(esp_timer_get_time()>=c->until)return MBEDTLS_ERR_SSL_TIMEOUT;
    int r=recv(c->fd,p,n,0);
    return r>=0?r:MBEDTLS_ERR_SSL_TIMEOUT;
}
static bool transfer(client_t *c,uint8_t *p,size_t n,bool output) {
    while(n) {
        int r=output?mbedtls_ssl_write(&c->ssl,p,n):mbedtls_ssl_read(&c->ssl,p,n);
        if(r<=0)return false;
        p+=r;n-=r;
    }
    return true;
}
static bool reply(client_t *c,const char *s) {
    return transfer(c,(uint8_t*)s,strlen(s),true);
}
static bool stage(client_t *c,uint32_t len,const uint8_t *digest,uint8_t *buf) {
    const esp_partition_t *part=esp_ota_get_next_update_partition(NULL);
    if(!part || lh_admin_pending() || len<1024 || len>part->size || part==esp_ota_get_running_partition()) return false;
    staged=NULL;
    esp_ota_handle_t h;
    if(esp_ota_begin(part,OTA_WITH_SEQUENTIAL_WRITES,&h)!=ESP_OK)return false;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    bool ok=!mbedtls_sha256_starts(&sha,0);
    c->until=esp_timer_get_time()+180000000;
    while(len && ok) {
        size_t n=len>4096?4096:len;
        ok=transfer(c,buf,n,false) && !mbedtls_sha256_update(&sha,buf,n)
            && esp_ota_write(h,buf,n)==ESP_OK;
        len-=n;
    }
    uint8_t actual[32];
    ok=ok && !mbedtls_sha256_finish(&sha,actual) && !memcmp(actual,digest,32);
    mbedtls_sha256_free(&sha);
    if(!ok){esp_ota_abort(h);return false;}
    if(esp_ota_end(h)!=ESP_OK)return false;
    esp_app_desc_t desc;
    if(esp_ota_get_partition_description(part,&desc)!=ESP_OK ||
       strncmp(desc.project_name,esp_app_get_description()->project_name,sizeof(desc.project_name)))return false;
    memcpy(staged_hash,digest,32);
    staged=part;
    return true;
}
// A single authenticated import is possible during a physically verified
// clock lease. No access to any credential bytes through the status reply.
#define ACCESSORY_LIMIT 3072u
extern bool lh_accessory_import(const uint8_t *data,size_t len);
typedef struct {
    const uint8_t *bytes;
    size_t len;
    SemaphoreHandle_t done;
    bool ok;
} accessory_job_t;
static void import_worker(void *arg){
    accessory_job_t *job=arg;
    job->ok=lh_accessory_import(job->bytes,job->len);
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}
static bool import_ready(uint8_t *buf){
    uint64_t utc;
    return !lh_admin_pending() && lh_wifi_ready() && lh_dcl_trusted_time(&utc) &&
        lh_accessory_load(buf,ACCESSORY_LIMIT)==0 && lh_bridge_vault_load(buf,LH_CONFIG_MAX)==0;
}
static bool import_accessory(client_t *c,uint8_t *buf,uint64_t rev,uint32_t len,const uint8_t *digest){
    if(!rev || !len || len>ACCESSORY_LIMIT || !lh_matter_maintenance_begin())return false;
    bool ok=false;
    uint64_t saved=0;
    uint8_t actual[32];
    accessory_job_t job={.bytes=buf,.len=len};
    if(lh_config_load(buf,LH_CONFIG_MAX,&saved)<=0 || saved!=rev || !import_ready(buf))goto done;
    if(!transfer(c,buf,len,false) || mbedtls_sha256(buf,len,actual,0) || memcmp(actual,digest,32))goto done;
    c->until=esp_timer_get_time()+135000000;
    job.done=xSemaphoreCreateBinary();
    // The Rust deadline cancels DCL work. Keep the input and job alive until
    // the worker returns, even if the maintenance client has disconnected.
    if(job.done && xTaskCreate(import_worker,"bridge-id",48*1024,&job,4,NULL)==pdPASS){
        xSemaphoreTake(job.done,portMAX_DELAY);
        ok=job.ok;
    }
done:
    if(job.done)vSemaphoreDelete(job.done);
    lh_wipe(buf,LH_CONFIG_MAX);
    lh_matter_maintenance_end();
    return ok;
}
extern int32_t lh_bridge_control(uint64_t revision,uint8_t op);
static bool dispatch(client_t *c,uint8_t *buf) {
    uint8_t hdr[45],hash[32];
    if(!transfer(c,hdr,sizeof(hdr),false))return false;
    uint64_t rev=0;
    uint32_t len=0;
    for(int i=1;i<9;i++)rev=(rev<<8)|hdr[i];
    for(int i=9;i<13;i++)len=(len<<8)|hdr[i];
    const uint8_t *digest=hdr+13;
    bool ok=false,reboot=false;
    char result[320],hex[65];
    uint64_t saved=0;
    if(len && hdr[0]!=3 && hdr[0]!=8 && hdr[0]!=18 && hdr[0]!=26 && hdr[0]!=27 &&
       hdr[0]!=29 && hdr[0]!=30 && hdr[0]!=32 && hdr[0]!=34 && hdr[0]!=35
#ifdef LIGHTHOME_PHONE_POWER
       && hdr[0]!=36
#endif
    )return false;
    switch(hdr[0]){
    case 1:
    case 2:{
        int n=lh_config_load(buf,LH_CONFIG_MAX,&saved);
        if(n<=0)break;
        if(hdr[0]==2){
            snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"topology\":",saved);
            if(reply(c,result)&&transfer(c,buf,n,true))reply(c,"}\n");
            return false;
        }
        unsigned lamps,wheels;
        lh_admin_masks(&lamps,&wheels);
        wifi_ap_record_t ap={0};
        esp_wifi_sta_get_ap_info(&ap);
        snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"running\":%s,\"lamps\":%u,\"wheels\":%u,\"slot\":\"%s\",\"pending\":%s,\"uptime_ms\":%" PRId64 ",\"free\":%u,\"rssi\":%d}\n",
            saved,lh_matter_route_busy()?"true":"false",lamps,wheels,esp_ota_get_running_partition()->label,
            lh_admin_pending()?"true":"false",esp_timer_get_time()/1000,(unsigned)esp_get_free_internal_heap_size(),ap.rssi);
        reply(c,result);return false;
    }
    case 3:
        if(len && len<=LH_CONFIG_MAX && transfer(c,buf,len,false) &&
           !mbedtls_sha256(buf,len,hash,0) && !memcmp(hash,digest,32) &&
           lh_remote_plan(rev,buf,len,result)){
            if(reply(c,result))reply(c,"\n");
            return false;
        }
        break;
    case 4:
        for(int i=0;i<32;i++)snprintf(hex+i*2,3,"%02x",digest[i]);
        ok=!lh_admin_pending() && lh_remote_apply(rev,hex);break;
    case 5:ok=!lh_admin_pending() && lh_remote_rebind(rev);break;
    case 6:ok=lh_admin_stop();break;
    case 7:ok=reboot=!lh_matter_route_busy();break;
    case 8:ok=stage(c,len,digest,buf);break;
    case 9:
        ok=reboot=staged && !lh_admin_pending() && !lh_matter_route_busy() && !memcmp(staged_hash,digest,32)
            && esp_ota_set_boot_partition(staged)==ESP_OK;
        break;
    case 12:
        if(!lh_radio_json((char*)buf,LH_CONFIG_MAX))break;
        if(reply(c,"{\"ok\":true,\"radio\":[") && reply(c,(char*)buf))reply(c,"]}\n");
        return false;
    case 13:ok=lh_remote_resume(rev);break;
#ifdef LIGHTHOME_PHONE_POWER
    // Only the PSK-authenticated owner can delegate phone control. The wire
    // contains a SHA-256 certificate fingerprint followed by the exact ID.
    case 36:{
        uint8_t grant[32+40+1]={0};
        if(!rev || rev==UINT64_MAX || lh_admin_pending() || len<33 || len>=sizeof(grant) ||
           !transfer(c,grant,len,false) || mbedtls_sha256(grant,len,hash,0) ||
           memcmp(hash,digest,32) || !memcmp(grant,(uint8_t[32]){0},32))break;
        bool valid=true;
        for(uint32_t i=32;i<len;i++){
            uint8_t b=grant[i];
            if((b<'a'||b>'z') && (i==32 || ((b<'0'||b>'9') && b!='-'))){
                valid=false;
                break;
            }
        }
        if(!valid || lh_config_load(buf,LH_CONFIG_MAX,&saved)<=0 || saved!=rev ||
           !lh_power_authorize(rev,grant,(const char *)(grant+32)))break;
        for(int i=0;i<32;i++)snprintf(hex+i*2,3,"%02x",digest[i]);
        snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"digest\":\"%s\",\"granted\":true}\n",rev,hex);
        reply(c,result);return false;
    }
    case 37:
        // Revocation must also work during a routing outage or topology change.
        if(rev || len || memcmp(digest,(uint8_t[32]){0},32) || !lh_power_revoke())break;
        reply(c,"{\"ok\":true,\"revoked\":true}\n");return false;
#endif
    case 34: // short-lived motion receiver plan
    case 35: // consume one matching plan
    case 30:{
        uint8_t wire[35];
        int topology_len;
        char fields[200]={0};
        if(!rev || !lh_matter_route_busy() || len!=sizeof(wire) ||
           !transfer(c,wire,len,false) || mbedtls_sha256(wire,len,hash,0) ||
           memcmp(hash,digest,32) || wire[34]>9 ||
           (topology_len=lh_config_load(buf,LH_CONFIG_MAX,&saved))<=0 || saved!=rev)break;
        if(hdr[0]!=30 && (wire[34]!=4 || lh_admin_pending()))break;
        if(wire[34]>=3){
            // Reuse the Rust target validator for the selected On/Off endpoint.
            uint8_t target[40]={[37]=6,[38]=1,[39]=2};
            memcpy(target,wire,34);
            if(!lh_binding_valid(buf,topology_len,target,1))break;
        }
        c->until=esp_timer_get_time()+35000000;
        if(!lh_zigbee_motion_check(hdr[0],rev,wire,fields))break;
        for(int i=0;i<32;i++)snprintf(hex+i*2,3,"%02x",digest[i]);
        int n=snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"digest\":\"%s\",%s}\n",
            rev,hex,fields);
        if(n>0 && (size_t)n<sizeof(result))reply(c,result);
        return false;
    }
    case 29:{
        // Slot, big-endian IEEE, endpoint, operation (0 off, 1 on, 2 read).
        uint8_t frame[11],ieee[8],on=0;
        if(!rev || len!=sizeof(frame) || !transfer(c,frame,len,false) ||
           mbedtls_sha256(frame,len,hash,0) || memcmp(hash,digest,32) ||
           lh_config_load(buf,LH_CONFIG_MAX,&saved)<=0 || saved!=rev)break;
        unsigned slot=frame[0];
        uint8_t ep=frame[9],op=frame[10];
        if(!ep || ep>240 || op>2 || !lh_admin_live_slot(rev,slot))break;
        for(unsigned i=0;i<8;i++)ieee[i]=frame[8-i];
        if(op!=2){
            uint64_t ticket=0;
            if(lh_admin_pending() ||
               lh_zigbee_bridge_power_begin(slot,ieee,ep,op,&ticket,&on)!=LH_ZIGBEE_BRIDGE_OK ||
               !ticket || on!=op)break;
            int64_t until=esp_timer_get_time()+5000000;
            uint8_t state;
            do{
                vTaskDelay(pdMS_TO_TICKS(50));
                state=lh_zigbee_bridge_power_status(slot,ieee,ep,ticket);
            }while((state==LH_ZIGBEE_BRIDGE_TICKET_PENDING || state==LH_ZIGBEE_BRIDGE_TICKET_LOCK_BUSY)
                && esp_timer_get_time()<until);
            if(state!=LH_ZIGBEE_BRIDGE_TICKET_CONFIRMED)break;
        }
        if(!lh_admin_live_slot(rev,slot) ||
           lh_zigbee_bridge_power_read(slot,ieee,ep,&on)!=LH_ZIGBEE_BRIDGE_OK ||
           (op!=2 && on!=op))break;
        for(int i=0;i<32;i++)snprintf(hex+i*2,3,"%02x",digest[i]);
        snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"digest\":\"%s\",\"on\":%s}\n",
            rev,hex,on?"true":"false");
        reply(c,result);return false;
    }
    case 25: case 26: case 27: case 28:{
        uint8_t wire[40]={0};
        if(hdr[0]==26 || hdr[0]==27){
            if(len!=sizeof(wire) || !transfer(c,wire,len,false) ||
               mbedtls_sha256(wire,len,hash,0) || memcmp(hash,digest,32))break;
        }
        for(int i=0;i<32;i++)snprintf(hex+i*2,3,"%02x",digest[i]);
        c->until=esp_timer_get_time()+80000000;
        if(!binding_request(hdr[0],rev,wire,hex,buf,result))break;
        reply(c,result);return false;
    }
    case 19: case 20: case 21: case 22: case 23: case 24:
        if(hdr[0]==23)c->until=esp_timer_get_time()+80000000;
        if(!lh_zigbee_request(hdr[0],rev,buf,result))break;
        reply(c,result);return false;
    case 17:{
        if(!rev || lh_config_load(buf,LH_CONFIG_MAX,&saved)<=0 || saved!=rev)break;
        int n=lh_accessory_load(buf,ACCESSORY_LIMIT);
        bool ready=n==0 && !lh_matter_route_busy() && import_ready(buf);
        lh_wipe(buf,LH_CONFIG_MAX);
        snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"identity\":\"%s\",\"eligible\":%s}\n",
            saved,n<0?"unavailable":n?"stored":"empty",ready?"true":"false");
        reply(c,result);return false;
    }
    case 18:
        if(!import_accessory(c,buf,rev,len,digest))break;
        snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"identity\":\"stored\",\"eligible\":false}\n",rev);
        reply(c,result);return false;
    case 14: case 15: case 16:{
        if(!rev || lh_config_load(buf,LH_CONFIG_MAX,&saved)<=0 || saved!=rev)break;
        if(hdr[0]==15 && (lh_admin_pending() || !lh_wifi_ready() || !lh_matter_route_busy()))break;
        int32_t phase=lh_bridge_control(rev,hdr[0]);
        if(phase<0)break;
        snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"phase\":%" PRId32 "}\n",saved,phase);
        reply(c,result);return false;
    }
#ifdef LIGHTHOME_HAP
    case 31:
    case 32:
    case 33:{
        if(!rev || lh_config_load(buf,LH_CONFIG_MAX,&saved)<=0 || saved!=rev)break;
        if(hdr[0]==33 && !lh_homekit_reopen(rev))break;
        if(hdr[0]==32){
            if(len!=404 || !transfer(c,buf,len,false) || mbedtls_sha256(buf,len,hash,0) ||
               memcmp(hash,digest,32) || !lh_homekit_provision(buf))break;
            lh_wipe(buf,len);
        }
        unsigned devices;
        bool paired;
        const char *phase=lh_homekit_status(&devices,&paired);
        snprintf(result,sizeof(result),"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"phase\":\"%s\",\"devices\":%u,\"paired\":%s,"
            "\"psram\":%u,\"psramFree\":%u,\"internalFree\":%u,\"internalLargest\":%u}\n",
            saved,phase,devices,paired?"true":"false",(unsigned)esp_psram_get_size(),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
        reply(c,result);return false;
    }
#endif
    case 11:{
        timing_t snapshot[8];
        portENTER_CRITICAL(&metrics_lock);
        memcpy(snapshot,metrics,sizeof(metrics));
        portEXIT_CRITICAL(&metrics_lock);
        if(!reply(c,"{\"ok\":true,\"timings\":["))return false;
        for(int i=0;i<8;i++){
            timing_t m=snapshot[i];
            snprintf(result,sizeof(result),"%s[%u,%u,%u,%u]",i?",":"",m.count,m.last,
                m.count?(unsigned)(m.sum/m.count):0,m.peak);
            if(!reply(c,result))return false;
        }
        reply(c,"]}\n");return false;
    }
    case 10:
        ok=lh_admin_pending() && lh_wifi_ready() && lh_matter_route_busy() &&
            esp_ota_mark_app_valid_cancel_rollback()==ESP_OK;
        break;
    }
    reply(c,ok?"{\"ok\":true}\n":"{\"ok\":false}\n");
    return reboot;
}
static bool serve(int fd,const uint8_t key[32]){
    static const unsigned char id[]="lighthome-admin-v1";
    static const int suites[]={MBEDTLS_TLS_PSK_WITH_AES_128_GCM_SHA256,0};
    client_t *c=calloc(1,sizeof(*c));
    if(!c)return false;
    c->fd=fd;c->until=esp_timer_get_time()+12000000;
    bool reboot=false;
    struct timeval tv={.tv_sec=6};
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->cfg);
    if(mbedtls_ssl_config_defaults(&c->cfg,MBEDTLS_SSL_IS_SERVER,MBEDTLS_SSL_TRANSPORT_STREAM,MBEDTLS_SSL_PRESET_DEFAULT))goto done;
    mbedtls_ssl_conf_rng(&c->cfg,rng,NULL);
    mbedtls_ssl_conf_ciphersuites(&c->cfg,suites);
    mbedtls_ssl_conf_min_tls_version(&c->cfg,MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&c->cfg,MBEDTLS_SSL_VERSION_TLS1_2);
    if(mbedtls_ssl_conf_psk(&c->cfg,key,32,id,sizeof(id)-1)||mbedtls_ssl_setup(&c->ssl,&c->cfg))goto done;
    mbedtls_ssl_set_bio(&c->ssl,c,transmit,receive,NULL);
    if(!mbedtls_ssl_handshake(&c->ssl)){
        uint8_t *buf=heap_caps_malloc(LH_CONFIG_MAX,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(buf){
            reboot=dispatch(c,buf);
            lh_wipe(buf,LH_CONFIG_MAX);free(buf);
        }
        mbedtls_ssl_close_notify(&c->ssl);
    }
done:
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->cfg);
    free(c);return reboot;
}
static void listener(void *arg){
    uint8_t key[32];
    while(!lh_wifi_ready() || !lh_admin_key(key))vTaskDelay(pdMS_TO_TICKS(10000));
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_port=htons(8444),.sin_addr.s_addr=INADDR_ANY};
    for(;;){
        int fd=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        if(fd>=0){
            int one=1;
            setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
            if(!bind(fd,(void*)&addr,sizeof(addr)) && !listen(fd,1)){
                while(lh_wifi_ready()){
                    int client=accept(fd,NULL,NULL);
                    if(client<0)break;
                    bool restart=serve(client,key);
                    close(client);
                    vTaskDelay(pdMS_TO_TICKS(200));
                    if(restart)esp_restart();
                }
            }
            close(fd);
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
void lh_admin_start(void){
    if(lh_admin_pending()){
        esp_timer_handle_t t;
        esp_timer_create_args_t opts={.callback=rollback,.name="ota_guard"};
        ESP_ERROR_CHECK(esp_timer_create(&opts,&t));
        ESP_ERROR_CHECK(esp_timer_start_once(t,240000000));
    }
    if(xTaskCreate(listener,"lh-admin",10240,NULL,2,NULL)!=pdPASS && lh_admin_pending())esp_restart();
}
#endif
