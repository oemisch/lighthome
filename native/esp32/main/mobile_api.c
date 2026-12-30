#include "mobile_https.h"
#include "mobile_setup.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "admin.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "vault.h"
#include "wifi.h"

#define BODY_MAX 2048
#define INSPECTION_LIFETIME_US (300LL * 1000000)

enum field {ID, MODE, QR, SSID, PASSWORD, DATASET, NODE, REVISION, ENDPOINT,
            PROFILE, NAME, INSPECTION, DIGEST, MANUAL, FIELD_COUNT};
#define KEY(field) (1u << (field))
static const char *const keys[]={
    "id","mode","qr","ssid","password","dataset","node","revision","endpoint",
    "profile","name","inspection","digest","manual"
};
typedef struct {char *value[FIELD_COUNT]; unsigned fields; uint16_t endpoint;} body_t;

static int nibble(char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    if(c>='A'&&c<='F')return c-'A'+10;
    return -1;
}
static bool lower_hex(const char *text,size_t size){
    if(!text||strlen(text)!=size)return false;
    for(size_t i=0;i<size;i++)
        if(nibble(text[i])<0||(text[i]>='A'&&text[i]<='F'))return false;
    return true;
}
static void skip_space(char **p){
    while(**p==' '||**p=='\n'||**p=='\r'||**p=='\t')++*p;
}
// Decode in place to wipe the entire request even on malformed input. Use
// UTF-8 literals and quote, slash and backslash escapes for API strings.
static char *json_string(char **p){
    if(**p!='"')return NULL;
    char *start=++*p;
    char *out=start;
    while(**p&&**p!='"'){
        unsigned char c=(unsigned char)*(*p)++;
        if(c=='\\'){
            c=(unsigned char)**p;
            if(c!='"'&&c!='\\'&&c!='/')return NULL;
            ++*p;
        }else if(c<0x20)return NULL;
        *out++=(char)c;
    }
    if(**p!='"')return NULL;
    ++*p;
    *out=0;
    return start;
}
static bool decimal(const char *s,uint64_t limit,uint64_t *out){
    if(!s||!*s||(*s=='0'&&s[1]))return false;
    uint64_t value=0;
    for(;*s;s++){
        if(*s<'0'||*s>'9')return false;
        unsigned d=(unsigned)(*s-'0');
        if(value>limit/10||(value==limit/10&&d>limit%10))return false;
        value=value*10+d;
    }
    *out=value;
    return true;
}
static bool parse_body(char *p,body_t *result){
    skip_space(&p);
    if(*p++!='{')return false;
    for(;;){
        skip_space(&p);
        char *key=json_string(&p);
        if(!key)return false;
        unsigned field=0;
        while(field<FIELD_COUNT&&strcmp(key,keys[field]))field++;
        if(field==FIELD_COUNT||(result->fields&KEY(field)))return false;
        result->fields|=KEY(field);
        skip_space(&p);
        if(*p++!=':')return false;
        skip_space(&p);
        if(field==ENDPOINT){
            char *start=p;
            while(*p>='0'&&*p<='9')p++;
            const char delimiter=*p;
            *p=0;
            uint64_t value;
            bool valid=decimal(start,65534,&value)&&value>0;
            *p=delimiter;
            if(!valid)return false;
            result->endpoint=(uint16_t)value;
        }else if(!(result->value[field]=json_string(&p)))return false;
        skip_space(&p);
        if(*p=='}'){
            p++;
            skip_space(&p);
            return *p==0;
        }
        if(*p++!=',')return false;
    }
}
static void response_headers(httpd_req_t *r,const char *status){
    httpd_resp_set_status(r,status);
    httpd_resp_set_type(r,"application/json");
    httpd_resp_set_hdr(r,"Cache-Control","no-store");
}
static esp_err_t json(httpd_req_t *r,const char *status,const char *payload){
    response_headers(r,status);
    return httpd_resp_sendstr(r,payload);
}
static esp_err_t bad_request(httpd_req_t *r){
    return json(r,"400 Bad Request","{\"error\":\"invalid_request\"}");
}
static esp_err_t conflict(httpd_req_t *r){
    return json(r,"409 Conflict","{\"error\":\"operation_unavailable\"}");
}
static esp_err_t unavailable(httpd_req_t *r){
    return json(r,"503 Service Unavailable","{\"error\":\"controller_unavailable\"}");
}
static esp_err_t unknown_endpoint(httpd_req_t *r){
    return json(r,"404 Not Found","{\"error\":\"unknown_endpoint\"}");
}
static const char *const profiles[]={"none","white","level","outlet","rgb"};
static const char *const modes[]={"network","wifi","thread","inspect","reconcile"};
static const char *const states[]={"idle","running","succeeded","failed","cancelled"};
static esp_err_t operation_response(httpd_req_t *r,const char *id,bool accepted){
    lh_matter_operation_t op;
    if(!lh_matter_operation(id,&op))
        return json(r,"404 Not Found","{\"error\":\"operation_not_found\"}");
    response_headers(r,accepted?"202 Accepted":"200 OK");
    char part[256];
    snprintf(part,sizeof(part),
        "{\"id\":\"%s\",\"state\":\"%s\",\"mode\":\"%s\",\"stage\":%u,\"trust_step\":%u,\"cancel_requested\":%s",
        id,states[op.state],modes[op.mode],op.stage,op.trust_step,op.cancel_requested?"true":"false");
    if(httpd_resp_sendstr_chunk(r,part)!=ESP_OK)return ESP_FAIL;
    if(op.node){
        snprintf(part,sizeof(part),",\"node\":\"%" PRIu64 "\"",op.node);
        if(httpd_resp_sendstr_chunk(r,part)!=ESP_OK)return ESP_FAIL;
    }
    if(op.state==PAIR_SUCCEEDED&&op.mode==PAIR_INSPECT){
        if(httpd_resp_sendstr_chunk(r,",\"endpoints\":[")!=ESP_OK)return ESP_FAIL;
        for(unsigned i=0;i<op.endpoint_count;i++){
            const lh_matter_endpoint_t *e=&op.endpoints[i];
            snprintf(part,sizeof(part),"%s{\"endpoint\":%u,\"flags\":%u,\"profile\":\"%s\"}",
                i?",":"",e->endpoint,e->flags,profiles[e->profile]);
            if(httpd_resp_sendstr_chunk(r,part)!=ESP_OK)return ESP_FAIL;
        }
        if(httpd_resp_sendstr_chunk(r,"]")!=ESP_OK)return ESP_FAIL;
    }
    if(httpd_resp_sendstr_chunk(r,"}")!=ESP_OK)return ESP_FAIL;
    return httpd_resp_sendstr_chunk(r,NULL);
}
static bool node_field(const char *text,uint64_t *node){
    return decimal(text,UINT64_C(0xffffffefffffffff),node)&&*node>0;
}
static bool qr_text(const char *qr){
    size_t len=strlen(qr);
    if(len<4||len>255||strncmp(qr,"MT:",3))return false;
    for(const char *s=qr+3;*s;s++)
        if(!((*s>='0'&&*s<='9')||(*s>='A'&&*s<='Z')||*s=='-'||*s=='.'))return false;
    return true;
}
static size_t decode_dataset(const char *text,uint8_t out[254]){
    const size_t len=strlen(text);
    if(!len||len>508||len%2)return 0;
    for(size_t i=0;i<len/2;i++){
        int high=nibble(text[2*i]),low=nibble(text[2*i+1]);
        if(high<0||low<0)return 0;
        out[i]=(uint8_t)(high*16+low);
    }
    return len/2;
}
static esp_err_t start_operation(httpd_req_t *r,const body_t *body){
    const char *id=body->value[ID];
    if(!lower_hex(id,32))return bad_request(r);
    lh_matter_mobile_request_t op={.id=id};
    const bool enroll=!strcmp(r->uri,"/v1/pair");
    if(enroll){
        const bool manual=(body->fields&KEY(MANUAL))!=0;
        const unsigned required=KEY(ID)|KEY(MODE)|(manual?KEY(MANUAL):KEY(QR));
        if((body->fields&required)!=required)return bad_request(r);
        const char *mode=body->value[MODE];
        if(manual){
            if(body->fields!=required||strcmp(mode,"network")||
               !lh_manual11(body->value[MANUAL]))return bad_request(r);
        }else if(!qr_text(body->value[QR]))return bad_request(r);
        op.setup=body->value[manual?MANUAL:QR];
        if(!strcmp(mode,"wifi")&&body->fields==(required|KEY(SSID)|KEY(PASSWORD))){
            op.mode=PAIR_WIFI;
            op.network=(const uint8_t *)body->value[SSID];
            op.password=(const uint8_t *)body->value[PASSWORD];
            op.network_len=strlen(body->value[SSID]);
            op.password_len=strlen(body->value[PASSWORD]);
            if(!op.network_len||op.network_len>32||op.password_len<8||op.password_len>64)
                return bad_request(r);
        }else if(!strcmp(mode,"thread")&&body->fields==(required|KEY(DATASET))){
            op.mode=PAIR_THREAD;
        }else if(strcmp(mode,"network")||body->fields!=required)return bad_request(r);
#if !CONFIG_LIGHTHOME_EXPERIMENTAL_MATTER_BLE
        if(op.mode==PAIR_WIFI||op.mode==PAIR_THREAD)
            return json(r,"422 Unprocessable Content","{\"error\":\"ble_unavailable\"}");
#endif
    }else{
        if(body->fields!=(KEY(ID)|KEY(NODE))||!node_field(body->value[NODE],&op.node))
            return bad_request(r);
        op.mode=!strcmp(r->uri,"/v1/inspect")?PAIR_INSPECT:PAIR_RECONCILE;
    }
    lh_matter_operation_t previous;
    if(lh_matter_operation(id,&previous)){
        if(previous.mode!=op.mode||(!enroll&&previous.node!=op.node))return conflict(r);
        return operation_response(r,id,false);
    }
    uint8_t dataset[254]={0};
    if(op.mode==PAIR_THREAD){
        op.network=dataset;
        op.network_len=decode_dataset(body->value[DATASET],dataset);
    }
    const bool valid=op.mode!=PAIR_THREAD||op.network_len>0;
    const bool queued=valid&&lh_vault_mobile_pair(&op);
    lh_wipe(dataset,sizeof(dataset));
    if(!valid)return bad_request(r);
    if(queued)return operation_response(r,id,true);
    if(lh_matter_operation(id,&previous))return operation_response(r,id,false);
    return conflict(r);
}
static esp_err_t peers(httpd_req_t *r){
    uint64_t local;
    lh_peer_ledger_t ledger;
    if(!lh_vault_public_peers(&local,&ledger))return unavailable(r);
    response_headers(r,"200 OK");
    char part[200];
    snprintf(part,sizeof(part),"{\"local_node\":\"%" PRIu64 "\",\"peers\":[",local);
    if(httpd_resp_sendstr_chunk(r,part)!=ESP_OK)return ESP_FAIL;
    for(size_t i=0;i<ledger.count;i++){
        const lh_peer_entry_t *e=&ledger.entries[i];
        const char *state=e->state==LH_PEER_CONFIRMED?"confirmed":
            e->state==LH_PEER_COMPLETION_PENDING?"completion_pending":"reserved";
        snprintf(part,sizeof(part),"%s{\"node\":\"%" PRIu64 "\",\"vendor\":%u,\"product\":%u,\"state\":\"%s\"}",
            i?",":"",e->node,e->vid,e->pid,state);
        if(httpd_resp_sendstr_chunk(r,part)!=ESP_OK)return ESP_FAIL;
    }
    if(httpd_resp_sendstr_chunk(r,"]}")!=ESP_OK)return ESP_FAIL;
    return httpd_resp_sendstr_chunk(r,NULL);
}
static esp_err_t revision(httpd_req_t *r){
    uint8_t *current=malloc(LH_CONFIG_MAX);
    if(!current)return unavailable(r);
    uint64_t rev=0;
    int len=lh_config_load(current,LH_CONFIG_MAX,&rev);
    if(len<0){free(current);return unavailable(r);}
    char prefix[96];
    snprintf(prefix,sizeof(prefix),"{\"manual11\":true,\"revision\":\"%" PRIu64 "\",\"topology\":",rev);
    response_headers(r,"200 OK");
    esp_err_t result=httpd_resp_sendstr_chunk(r,prefix);
    if(result==ESP_OK)result=len?httpd_resp_send_chunk(r,(const char *)current,len):
        httpd_resp_sendstr_chunk(r,"null");
    free(current);
    if(result==ESP_OK)result=httpd_resp_sendstr_chunk(r,"}");
    if(result==ESP_OK)result=httpd_resp_sendstr_chunk(r,NULL);
    return result;
}
// Single HTTPS worker. The config layer owns and verifies the plan bytes.
static struct {
    uint64_t revision,node;
    uint16_t endpoint;
    uint8_t profile;
    char digest[65],inspection[LH_MOBILE_ID_SIZE];
} registration;
static bool inspected(const char *id,uint64_t node,uint16_t endpoint,uint8_t profile){
    lh_matter_operation_t op;
    if(!lh_matter_operation(id,&op)||op.state!=PAIR_SUCCEEDED||op.mode!=PAIR_INSPECT||
       op.node!=node||esp_timer_get_time()-op.finished_at>INSPECTION_LIFETIME_US)return false;
    for(unsigned i=0;i<op.endpoint_count;i++)
        if(op.endpoints[i].endpoint==endpoint&&op.endpoints[i].profile==profile)return true;
    return false;
}
static uint8_t profile_number(const char *profile){
    for(uint8_t i=1;i<sizeof(profiles)/sizeof(profiles[0]);i++)if(!strcmp(profile,profiles[i]))return i;
    return 0;
}
static bool safe_role(const char *name){
    if(!*name||strlen(name)>64)return false;
    for(const char *c=name;*c;c++)
        if(!((*c>='a'&&*c<='z')||(*c>='A'&&*c<='Z')||(*c>='0'&&*c<='9')||
             *c=='_'||*c=='-'||*c=='.'))return false;
    return true;
}
static esp_err_t registration_error(httpd_req_t *r,lh_config_registration_result_t result){
    switch(result){
    case LH_CONFIG_REGISTRATION_UNAVAILABLE:
    case LH_CONFIG_REGISTRATION_COMMIT_FAILED:return unavailable(r);
    case LH_CONFIG_REGISTRATION_STALE_REVISION:
        return json(r,"409 Conflict","{\"error\":\"stale_revision\"}");
    case LH_CONFIG_REGISTRATION_STALE_PLAN:
        return json(r,"409 Conflict","{\"error\":\"stale_plan\"}");
    case LH_CONFIG_REGISTRATION_INVALID:
        return json(r,"422 Unprocessable Content","{\"error\":\"invalid_registration\"}");
    default:return conflict(r);
    }
}
static esp_err_t inspection_required(httpd_req_t *r){
    return json(r,"409 Conflict","{\"error\":\"inspection_required\"}");
}
static esp_err_t plan(httpd_req_t *r,const body_t *body){
    if(body->fields!=(KEY(REVISION)|KEY(NODE)|KEY(ENDPOINT)|KEY(PROFILE)|KEY(NAME)|KEY(INSPECTION)))
        return bad_request(r);
    uint64_t rev,node;
    uint8_t profile=profile_number(body->value[PROFILE]);
    const char *name=body->value[NAME],*inspection=body->value[INSPECTION];
    if(!decimal(body->value[REVISION],UINT64_MAX,&rev)||!node_field(body->value[NODE],&node)||
       !profile||!safe_role(name)||!lower_hex(inspection,32))return bad_request(r);
    if(!inspected(inspection,node,body->endpoint,profile))return inspection_required(r);
    if(!lh_vault_mobile_registration_allowed())return conflict(r);
    lh_config_registration_result_t result=lh_config_registration_plan(rev,node,body->endpoint,
        profile,name,registration.digest);
    if(result!=LH_CONFIG_REGISTRATION_OK)return registration_error(r,result);
    registration.revision=rev;
    registration.node=node;
    registration.endpoint=body->endpoint;
    registration.profile=profile;
    memcpy(registration.inspection,inspection,LH_MOBILE_ID_SIZE);
    char payload[301];
    snprintf(payload,sizeof(payload),
        "{\"revision\":\"%" PRIu64 "\",\"node\":\"%" PRIu64 "\",\"endpoint\":%u,\"profile\":\"%s\",\"name\":\"%s\",\"digest\":\"%s\"}",
        rev,node,body->endpoint,profiles[profile],name,registration.digest);
    return json(r,"200 OK",payload);
}
static esp_err_t apply(httpd_req_t *r,const body_t *body){
    uint64_t rev,new_revision;
    if(body->fields!=(KEY(REVISION)|KEY(DIGEST))||
       !decimal(body->value[REVISION],UINT64_MAX,&rev)||!lower_hex(body->value[DIGEST],64))
        return bad_request(r);
    if(registration.revision!=rev||strcmp(registration.digest,body->value[DIGEST]))
        return registration_error(r,LH_CONFIG_REGISTRATION_STALE_PLAN);
    if(!inspected(registration.inspection,registration.node,registration.endpoint,registration.profile))
        return inspection_required(r);
    if(!lh_vault_mobile_registration_allowed())return conflict(r);
    lh_config_registration_result_t result=lh_config_registration_apply(rev,registration.digest,
        registration.node,registration.endpoint,registration.profile,&new_revision);
    if(result!=LH_CONFIG_REGISTRATION_OK)return registration_error(r,result);
    memset(&registration,0,sizeof(registration));
    char payload[48];
    snprintf(payload,sizeof(payload),"{\"revision\":\"%" PRIu64 "\"}",new_revision);
    return json(r,"200 OK",payload);
}
static esp_err_t post(httpd_req_t *r,const body_t *body){
    if(!strcmp(r->uri,"/v1/pair")||!strcmp(r->uri,"/v1/inspect")||
       !strcmp(r->uri,"/v1/reconcile"))return start_operation(r,body);
    static const char *const paths[]={
        "/v1/zigbee/status","/v1/zigbee/resume","/v1/zigbee/open",
        "/v1/zigbee/close","/v1/zigbee/probe","/v1/zigbee/inventory"
    };
    for(unsigned i=0;i<sizeof(paths)/sizeof(paths[0]);i++){
        if(strcmp(r->uri,paths[i]))continue;
        uint64_t rev;
        if(body->fields!=KEY(REVISION)||!decimal(body->value[REVISION],UINT64_MAX,&rev)||!rev)
            return bad_request(r);
        uint8_t *scratch=malloc(LH_CONFIG_MAX);
        if(!scratch)return unavailable(r);
        char result[320];
        bool ok=lh_zigbee_request(19+i,rev,scratch,result);
        lh_wipe(scratch,LH_CONFIG_MAX);
        free(scratch);
        return ok?json(r,"200 OK",result):conflict(r);
    }
    if(!strcmp(r->uri,"/v1/register/plan"))return plan(r,body);
    if(!strcmp(r->uri,"/v1/register/apply"))return apply(r,body);
    if(!strcmp(r->uri,"/v1/cancel")){
        const char *id=body->value[ID];
        if(body->fields!=KEY(ID)||!lower_hex(id,32))return bad_request(r);
        lh_matter_cancel_operation(id);
        return operation_response(r,id,false);
    }
    return unknown_endpoint(r);
}
esp_err_t lh_mobile_handle(httpd_req_t *r){
    if(r->method==HTTP_GET){
        if(!strcmp(r->uri,"/v1/peers"))return peers(r);
        if(!strcmp(r->uri,"/v1/config"))return revision(r);
        const char prefix[]="/v1/operation?id=";
        if(!strncmp(r->uri,prefix,sizeof(prefix)-1)){
            const char *id=r->uri+sizeof(prefix)-1;
            return lower_hex(id,32)?operation_response(r,id,false):bad_request(r);
        }
        return unknown_endpoint(r);
    }
    if(!r->content_len||r->content_len>BODY_MAX)
        return json(r,"413 Content Too Large","{\"error\":\"invalid_request_size\"}");
    char content_type[24];
    if(httpd_req_get_hdr_value_str(r,"Content-Type",content_type,sizeof(content_type))!=ESP_OK||
       strcmp(content_type,"application/json"))
        return json(r,"415 Unsupported Media Type","{\"error\":\"expected_json\"}");
    const size_t length=r->content_len;
    char *buffer=calloc(length+1,1);
    if(!buffer)return unavailable(r);
    const int64_t deadline=esp_timer_get_time()+5000000;
    size_t received=0;
    while(received<length&&esp_timer_get_time()<deadline){
        int count=httpd_req_recv(r,buffer+received,length-received);
        if(count<=0)break;
        received+=(size_t)count;
    }
    body_t body={0};
    esp_err_t response=received==length&&!memchr(buffer,0,length)&&parse_body(buffer,&body)
        ?post(r,&body):bad_request(r);
    lh_wipe(buffer,length+1);
    free(buffer);
    return response;
}
