#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mobile_https.h"
#include "vault.h"
#include "config.h"

#define ID_A "11111111111111111111111111111111"
#define ID_B "22222222222222222222222222222222"
#define DIGEST "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
static unsigned starts, wipes;
static bool running, registered, owned=true;
static int64_t now;

int64_t esp_timer_get_time(void){return now;}
void lh_wipe(void *p,size_t n){memset(p,0,n);wipes++;}
esp_err_t httpd_resp_set_status(httpd_req_t *r,const char *s){strcpy(r->status,s);return ESP_OK;}
esp_err_t httpd_resp_set_type(httpd_req_t *r,const char *s){(void)r;(void)s;return ESP_OK;}
esp_err_t httpd_resp_set_hdr(httpd_req_t *r,const char *k,const char *v){
    (void)r;assert(!strcmp(k,"Cache-Control")&&!strcmp(v,"no-store"));return ESP_OK;
}
esp_err_t httpd_resp_sendstr_chunk(httpd_req_t *r,const char *s){
    if(s){assert(strlen(r->output)+strlen(s)<sizeof(r->output));strcat(r->output,s);}
    return ESP_OK;
}
esp_err_t httpd_resp_sendstr(httpd_req_t *r,const char *s){return httpd_resp_sendstr_chunk(r,s);}
esp_err_t httpd_resp_send_chunk(httpd_req_t *r,const char *s,size_t size){
    assert(strlen(r->output)+size<sizeof(r->output));
    strncat(r->output,s,size);return ESP_OK;
}
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r,const char *k,char *v,size_t n){
    (void)r;assert(!strcmp(k,"Content-Type")&&n>sizeof("application/json"));
    strcpy(v,"application/json");return ESP_OK;
}
int httpd_req_recv(httpd_req_t *r,char *p,size_t n){
    if(n>11)n=11;
    memcpy(p,r->body+r->offset,n);r->offset+=n;return (int)n;
}
bool lh_vault_mobile_pair(const lh_matter_mobile_request_t *r){
    assert(!strcmp(r->id,ID_A)&&r->mode==PAIR_WIFI);
    assert(r->network_len==4&&!memcmp(r->network,"A\"BC",4));
    starts++;running=true;return true;
}
bool lh_matter_operation(const char *id,lh_matter_operation_t *out){
    if(!strcmp(id,ID_A)&&starts){
        *out=(lh_matter_operation_t){.mode=PAIR_WIFI,.state=running?PAIR_RUNNING:PAIR_CANCELLED};
        return true;
    }
    if(strcmp(id,ID_B))return false;
    *out=(lh_matter_operation_t){.state=PAIR_SUCCEEDED,.mode=PAIR_INSPECT,.node=17,
        .endpoint_count=2,.endpoints={{.endpoint=2,.profile=1},{.endpoint=3,.flags=0x57,.profile=4}}};
    return true;
}
bool lh_matter_cancel_operation(const char *id){
    if(strcmp(id,ID_A))return false;
    running=false;return true;
}
bool lh_vault_public_peers(uint64_t *local,lh_peer_ledger_t *ledger){
    *local=99;*ledger=(lh_peer_ledger_t){0};return true;
}
bool lh_vault_mobile_registration_allowed(void){return owned;}
int lh_config_load(uint8_t *p,size_t n,uint64_t *revision){
    (void)p;(void)n;*revision=registered?2:1;return 0;
}
lh_config_registration_result_t lh_config_registration_plan(uint64_t rev,uint64_t node,
    uint16_t endpoint,uint8_t profile,const char *id,char digest[65]){
    assert(rev==1&&node==17&&!strcmp(id,"desk-light"));
    assert((endpoint==2&&profile==1)||(endpoint==3&&profile==4));
    strcpy(digest,DIGEST);return LH_CONFIG_REGISTRATION_OK;
}
lh_config_registration_result_t lh_config_registration_apply(uint64_t rev,const char *digest,
    uint64_t node,uint16_t endpoint,uint8_t profile,uint64_t *revision){
    assert(rev==1&&node==17&&endpoint==2&&profile==1&&!strcmp(digest,DIGEST));
    registered=true;*revision=2;return LH_CONFIG_REGISTRATION_OK;
}
static void check(const char *uri,const char *body,const char *status,const char *output){
    httpd_req_t r={.uri=uri,.method=body?HTTP_POST:HTTP_GET,
        .body=body,.content_len=body?strlen(body):0};
    assert(lh_mobile_handle(&r)==ESP_OK);
    assert(!strncmp(r.status,status,3));
    assert(strstr(r.output,output)&&!strstr(r.output,"MT:")&&!strstr(r.output,"synthetic-private"));
}
int main(void){
    check("/v1/pair","{\"id\":\"" ID_A "\",\"id\":\"" ID_A "\"}","400","invalid_request");
    check("/v1/pair","{\"id\":\"" ID_A "\",\"mode\":\"wifi\",\"qr\":\"MT:X\","
        "\"ssid\":\"A\\\"BC\",\"password\":\"synthetic-private\"}","202","running");
    check("/v1/pair","{\"id\":\"" ID_A "\",\"mode\":\"wifi\",\"qr\":\"MT:X\","
        "\"ssid\":\"A\\\"BC\",\"password\":\"synthetic-private\"}","200","running");
    assert(starts==1&&wipes==4);
    check("/v1/operation?id=" ID_A,NULL,"200","running");
    check("/v1/cancel","{\"id\":\"" ID_A "\"}","200","cancelled");
    check("/v1/operation?id=" ID_B,NULL,"200","\"profile\":\"white\"");
    check("/v1/operation?id=" ID_B,NULL,"200","\"profile\":\"rgb\"");
    check("/v1/register/plan","{\"revision\":\"1\",\"node\":\"17\",\"endpoint\":2,\"profile\":\"rgb\","
        "\"name\":\"desk-light\",\"inspection\":\"" ID_B "\"}","409","inspection_required");
    check("/v1/register/plan","{\"revision\":\"1\",\"node\":\"17\",\"endpoint\":3,\"profile\":\"rgb\","
        "\"name\":\"desk-light\",\"inspection\":\"" ID_B "\"}","200","\"profile\":\"rgb\"");
    const char *plan="{\"revision\":\"1\",\"node\":\"17\",\"endpoint\":2,\"profile\":\"white\","
        "\"name\":\"desk-light\",\"inspection\":\"" ID_B "\"}";
    check("/v1/register/plan",plan,"200",DIGEST);
    const char *apply="{\"revision\":\"1\",\"digest\":\"" DIGEST "\"}";
    owned=false;
    check("/v1/register/apply",apply,"409","operation_unavailable");
    owned=true;
    now=301000000;
    check("/v1/register/apply",apply,"409","inspection_required");
    now=1000000;
    check("/v1/register/apply",apply,"200","\"revision\":\"2\"");
    check("/v1/config",NULL,"200","\"revision\":\"2\",\"topology\":null");
    check("/v1/register/apply",apply,"409","stale_plan");
    assert(registered);
    puts("Mobile API bounded requests, duplicate IDs, redaction, cancellation and inspection-bound registration passed");
    return 0;
}
