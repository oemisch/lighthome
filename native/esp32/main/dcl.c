// Device-attestation trust transport. No setup code or private identity is
// sent; only public DCL PKI lookup paths. No testnet, redirects, or TLS bypass.
#include "dcl.h"
#include "dcl_path.h"
#include "matter.h"
#include "wifi.h"
#include "sdkconfig.h"
#include "esp_console.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/base64.h"
#include "mbedtls/x509_crt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <sys/time.h>
#include <time.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>

#if !CONFIG_MBEDTLS_HAVE_TIME_DATE || !CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#error "DCL trust requires certificate validity and verified TLS bundle"
#endif

#define DCL_HOST "https://on.dcl.csa-iot.org"
#define CLOCK_WINDOW_US (20LL*60*1000000)
#define MIN_TIME UINT64_C(1704067200) // 2024-01-01 UTC
#define MAX_TIME UINT64_C(4102444800) // 2100-01-01 UTC
#define MAX_BODY 65536
static portMUX_TYPE clock_lock=portMUX_INITIALIZER_UNLOCKED;
static uint64_t base_utc;
static int64_t base_us;

bool lh_dcl_trusted_time(uint64_t *result){
    if(!result)return false;
    portENTER_CRITICAL(&clock_lock);
    uint64_t utc=base_utc;int64_t start=base_us;
    portEXIT_CRITICAL(&clock_lock);
    int64_t elapsed=esp_timer_get_time()-start;
    if(!utc||elapsed<0||elapsed>CLOCK_WINDOW_US)return false;
    uint64_t expected=utc+(uint64_t)(elapsed/1000000);
    time_t wall=time(NULL);
    if(wall<0||(uint64_t)wall+2<expected||(uint64_t)wall>expected+2)return false;
    *result=expected;return true;
}
static int clock_set(int argc,char **argv){
    if(argc!=2||lh_matter_route_busy()||!argv[1][0])return 1;
    for(const char *s=argv[1];*s;s++)if(*s<'0'||*s>'9')return 1;
    errno=0;char *end=NULL;
    unsigned long long value=strtoull(argv[1],&end,10);
    if(errno||*end||value<MIN_TIME||value>MAX_TIME)return 1;
    struct timeval tv={.tv_sec=(time_t)value,.tv_usec=0};
    if(settimeofday(&tv,NULL))return 1;
    int64_t now=esp_timer_get_time();
    portENTER_CRITICAL(&clock_lock);base_utc=value;base_us=now;portEXIT_CRITICAL(&clock_lock);
    puts("Commissioning UTC established for this boot for 20 minutes. Verify this was the correct time.");
    return 0;
}
static int clock_status(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    uint64_t now=0;
    if(lh_dcl_trusted_time(&now))printf("commission_trusted_utc=%" PRIu64 "\n",now);
    else puts("commission_trusted_utc=unavailable");
    return 0;
}
typedef struct {uint8_t *out;size_t cap,len;int64_t deadline;bool failed;} response_t;
static esp_err_t event(esp_http_client_event_t *e){
    response_t *r=e->user_data;
    if(!r||esp_timer_get_time()>r->deadline){if(r)r->failed=true;return ESP_FAIL;}
    if(e->event_id==HTTP_EVENT_ON_DATA){
        if(e->data_len<0||(size_t)e->data_len>r->cap-r->len){r->failed=true;return ESP_FAIL;}
        memcpy(r->out+r->len,e->data,e->data_len);r->len+=e->data_len;
    }
    return ESP_OK;
}
// Single-flight worker publishes numeric diagnostics only. Never log URLs,
// certificates, response bodies or commissioning input.
static struct { int error,tls,flags,status,bytes,ms,largest,stack; } diag;
static int dcl_status(int argc,char **argv){
    (void)argv;
    if(argc!=1)return 1;
    portENTER_CRITICAL(&clock_lock);
    __typeof__(diag) copy=diag;
    portEXIT_CRITICAL(&clock_lock);
    printf("dcl_error=%d tls=%d flags=%d http=%d bytes=%d ms=%d largest=%d stack=%d\n",
        copy.error,copy.tls,copy.flags,copy.status,copy.bytes,copy.ms,copy.largest,copy.stack);
    return 0;
}
static int https_get(const char *url,const char *accept,uint8_t *out,size_t cap){
    uint64_t now;
    if(!out||!cap||cap>MAX_BODY||!lh_wifi_ready()||!lh_dcl_trusted_time(&now))return -1;
    int64_t start=esp_timer_get_time();
    __typeof__(diag) report={.error=ESP_ERR_NO_MEM,
        .largest=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)};
    response_t response={.out=out,.cap=cap,.deadline=esp_timer_get_time()+15LL*1000000};
    esp_http_client_config_t config={
        .url=url,.method=HTTP_METHOD_GET,.timeout_ms=10000,.disable_auto_redirect=true,
        .max_authorization_retries=-1,.transport_type=HTTP_TRANSPORT_OVER_SSL,
        .crt_bundle_attach=esp_crt_bundle_attach,.event_handler=event,.user_data=&response,
    };
    esp_http_client_handle_t client=esp_http_client_init(&config);
    int result=-1;
    if(client){
        if(esp_http_client_set_header(client,"Accept",accept)==ESP_OK&&
           esp_http_client_set_header(client,"Accept-Encoding","identity")==ESP_OK&&
           (report.error=esp_http_client_perform(client))==ESP_OK&&!response.failed&&
           esp_http_client_get_status_code(client)==200&&
           esp_http_client_is_complete_data_received(client)&&
           esp_timer_get_time()<=response.deadline&&lh_dcl_trusted_time(&now)&&response.len>0)
            result=(int)response.len;
        report.status=esp_http_client_get_status_code(client);
        esp_http_client_get_and_clear_last_tls_error(client,&report.tls,&report.flags);
        esp_http_client_cleanup(client);
    }
    report.bytes=response.len;
    report.ms=(esp_timer_get_time()-start)/1000;
    report.stack=uxTaskGetStackHighWaterMark(NULL);
    portENTER_CRITICAL(&clock_lock);diag=report;portEXIT_CRITICAL(&clock_lock);
    if(result<0)lh_wipe(out,cap);
    return result;
}
int lh_dcl_get(const char *path,uint8_t *out,size_t cap){
    if(!lh_dcl_allowed_path(path))return -1;
    size_t n=strlen(path)+sizeof(DCL_HOST);
    char *url=malloc(n);if(!url)return -1;
    snprintf(url,n,"%s%s",DCL_HOST,path);
    int result=https_get(url,"application/json",out,cap);
    free(url);return result;
}
// One outstanding heap-owned worker request. Cancellation cannot leave a
// FreeRTOS task writing into a dropped Rust future or caller's stack.
typedef struct {atomic_int state;void *reserve;bool crl;int result;char path[2048];uint8_t body[MAX_BODY];} lookup_t;
static atomic_bool lookup_busy;
static void free_lookup(lookup_t *job){free(job->reserve);free(job);atomic_store(&lookup_busy,false);}
static void lookup_task(void *ptr){
    lookup_t *job=ptr;
    job->result=job->crl?https_get(job->path,"application/pkix-crl, application/octet-stream",job->body,sizeof(job->body)):
        lh_dcl_get(job->path,job->body,sizeof(job->body));
    int running=0;
    if(!atomic_compare_exchange_strong(&job->state,&running,1))free_lookup(job);
    vTaskDelete(NULL);
}
static void *begin_lookup(const char *path,bool crl,bool probe){
    if(!(crl?lh_crl_url_allowed(path):lh_dcl_allowed_path(path)))return NULL;
    bool available=false;
    if(!atomic_compare_exchange_strong(&lookup_busy,&available,true))return NULL;
    portENTER_CRITICAL(&clock_lock);diag=(__typeof__(diag)){.error=-1};portEXIT_CRITICAL(&clock_lock);
    lookup_t *job=calloc(1,sizeof(*job));
    if(!job){atomic_store(&lookup_busy,false);return NULL;}
    // Model the internal stack used by the real pairing worker and keep
    // this contiguous block free from TLS allocations until cleanup.
    if(probe){
        job->reserve=heap_caps_malloc(48*1024,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
        if(!job->reserve){free_lookup(job);return NULL;}
    }
    atomic_init(&job->state,0);job->crl=crl;strcpy(job->path,path);
    if(xTaskCreate(lookup_task,"matter-dcl",12288,job,4,NULL)!=pdPASS){free_lookup(job);return NULL;}
    return job;
}
void *lh_dcl_begin(const char *path,bool crl){return begin_lookup(path,crl,false);}
int lh_dcl_poll(void *ptr,uint8_t *out,size_t cap){
    lookup_t *job=ptr;
    if(!job||!out)return -1;
    if(atomic_load(&job->state)==0)return 0;
    if(job->result<=0||(size_t)job->result>cap)return -1;
    memcpy(out,job->body,job->result);return job->result;
}
void lh_dcl_release(void *ptr){
    lookup_t *job=ptr;if(!job)return;
    int running=0;
    if(!atomic_compare_exchange_strong(&job->state,&running,2))free_lookup(job);
}
bool lh_dcl_paa_path(const uint8_t *issuer,size_t len,const uint8_t *skid,char *out,size_t cap){
    if(!issuer||!len||len>600||!skid||!out||cap>2048)return false;
    unsigned char base64[805];size_t b64_len=0;
    if(mbedtls_base64_encode(base64,sizeof(base64),&b64_len,issuer,len))return false;
    const char prefix[]="/dcl/pki/certificates/";
    if(cap<=sizeof(prefix))return false;
    memcpy(out,prefix,sizeof(prefix)-1);size_t pos=sizeof(prefix)-1;
    for(size_t i=0;i<b64_len;i++){
        const char *escape=base64[i]=='+'?"%2B":base64[i]=='/'?"%2F":base64[i]=='='?"%3D":NULL;
        size_t add=escape?3:1;
        if(add>=cap-pos)return false;
        if(escape)memcpy(out+pos,escape,add);else out[pos]=base64[i];
        pos+=add;
    }
    static const char hex[]="0123456789ABCDEF";
    if(cap-pos<61)return false;
    out[pos++]='/';
    for(unsigned i=0;i<20;i++){
        if(i)out[pos++]=':';
        out[pos++]=hex[skid[i]>>4];out[pos++]=hex[skid[i]&15];
    }
    out[pos]=0;return lh_dcl_allowed_path(out);
}
int lh_dcl_pem_der(const char *pem,size_t len,uint8_t *out,size_t cap){
    if(!pem||!out||!cap||!len||len>1600||memchr(pem,0,len))return -1;
    char *text=malloc(len+1);if(!text)return -1;
    memcpy(text,pem,len);text[len]=0;
    mbedtls_x509_crt cert;mbedtls_x509_crt_init(&cert);
    int result=-1;
    if(!mbedtls_x509_crt_parse(&cert,(const unsigned char*)text,len+1)&&
       !cert.next&&cert.raw.p&&cert.raw.len&&cert.raw.len<=cap){
        memcpy(out,cert.raw.p,cert.raw.len);result=(int)cert.raw.len;
    }
    mbedtls_x509_crt_free(&cert);free(text);
    return result;
}
// Exercise only the same allowlisted, public MainNet paths used in pairing.
// No trust material is installed or cached. Release transfers cleanup to
// the worker if the console returns before completion.
static int dcl_probe(int argc,char **argv){
    uint64_t now;
    if(argc!=2||lh_matter_route_busy()||!lh_dcl_trusted_time(&now))return 1;
    void *job=begin_lookup(argv[1],false,true);
    if(!job)return 1;
    lh_dcl_release(job);
    puts("DCL probe queued");
    return 0;
}
void lh_dcl_register_console(void){
    const esp_console_cmd_t cmds[]={
        {.command="dcl-probe",.help="Probe a public MainNet PKI path without enrollment",.func=dcl_probe},
        {.command="dcl-status",.help="Last trust lookup transport diagnostics",.func=dcl_status},
        {.command="commission-time-set",.help="Set physically verified current UTC epoch for pairing (20-minute trust window)",.func=clock_set},
        {.command="commission-time-status",.help="Show pairing clock validity",.func=clock_status},
    };
    for(unsigned i=0;i<sizeof(cmds)/sizeof(cmds[0]);i++)ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}
