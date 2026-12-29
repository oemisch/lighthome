// Actual topology console/NVS code linked against the firmware Rust parser.
// Independent in-memory NVS mock models old/new and indeterminate commits;
// it never opens a device, filesystem database or actual configuration.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../main/config.c"

static uint8_t persisted[HEADER+LH_CONFIG_MAX],pending[HEADER+LH_CONFIG_MAX];
static size_t persisted_len,pending_len;
static bool init_ok=true,busy,fail_open,fail_read,changed_read_length,fail_set,fail_commit,commit_then_error;
static uint64_t confirmed_peer;
static unsigned set_calls,commit_calls,hidden_calls;
static int64_t now_us=100;
static const char *input;
static const char first[]="{\"lamps\":[{\"id\":\"lab-lamp\",\"peer\":{\"type\":\"matter\",\"node\":\"101\"},\"endpoint\":1,\"profile\":\"white\"}],\"wheels\":[{\"id\":\"lab-wheel\",\"node\":\"201\",\"positions\":[{\"dim\":[\"lab-lamp\"],\"power\":[\"lab-lamp\"]},{},{}]}]}";
static const char second[]="{\"lamps\":[{\"id\":\"lab-lamp\",\"peer\":{\"type\":\"matter\",\"node\":\"101\"},\"endpoint\":1,\"profile\":\"white\",\"enabled\":false}],\"wheels\":[{\"id\":\"lab-wheel\",\"node\":\"201\",\"positions\":[{\"dim\":[\"lab-lamp\"],\"power\":[\"lab-lamp\"]},{},{}]}],\"colorProfile\":{\"gamma\":1.7}}";

void *lh_alloc(size_t size,size_t align){
    void *result=NULL;if(align<sizeof(void*))align=sizeof(void*);
    return posix_memalign(&result,align,size)==0?result:NULL;
}
void lh_free(void *ptr){free(ptr);}
_Noreturn void lh_abort(void){abort();}
_Noreturn void rust_eh_personality(void){abort();}
int64_t esp_timer_get_time(void){return now_us;}
bool lh_matter_route_busy(void){return busy;}
bool lh_matter_maintenance_begin(void){
    if(busy)return false;
    busy=true;return true;
}
void lh_matter_maintenance_end(void){assert(busy);busy=false;}
static bool boot_ready=true;
bool lh_vault_prepare_remote(uint64_t base,const uint8_t *json,size_t len,bool persist){
    assert(base>0 && json && len && (!persist || busy));
    return boot_ready;
}
bool lh_vault_peer_confirmed(uint64_t node){return node==confirmed_peer;}
bool lh_hidden_input(const char *prompt,char *out,size_t cap){
    assert(!strcmp(prompt,"Candidate topology JSON (single line)"));hidden_calls++;
    if(!input)return false;
    assert(strlen(input)<cap);strcpy(out,input);return true;
}
esp_err_t esp_console_cmd_register(const esp_console_cmd_t *c){assert(c->func);return ESP_OK;}
esp_err_t nvs_flash_init_partition(const char *p){assert(!strcmp(p,PART));return init_ok?ESP_OK:ESP_FAIL;}
esp_err_t nvs_open_from_partition(const char *p,const char *n,int mode,nvs_handle_t *h){
    assert(!strcmp(p,PART)&&!strcmp(n,NS));
    if(fail_open)return ESP_FAIL;
    if(mode==NVS_READONLY&&!persisted_len)return ESP_ERR_NVS_NOT_FOUND;
    *h=mode;pending_len=0;return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char *k,void *out,size_t *size){
    assert(h==NVS_READONLY&&!strcmp(k,KEY));
    if(fail_read)return ESP_FAIL;
    if(!persisted_len)return ESP_ERR_NVS_NOT_FOUND;
    if(!out){*size=persisted_len;return ESP_OK;}
    assert(*size>=persisted_len&&persisted_len<=sizeof(persisted));
    memcpy(out,persisted,persisted_len);
    *size=changed_read_length?persisted_len-1:persisted_len;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *k,const void *in,size_t size){
    assert(h==NVS_READWRITE&&!strcmp(k,KEY));set_calls++;
    assert(size<=sizeof(pending));
    if(fail_set)return ESP_FAIL;
    memcpy(pending,in,size);pending_len=size;return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h){
    assert(h==NVS_READWRITE&&pending_len>HEADER);commit_calls++;
    if(fail_commit)return ESP_FAIL;
    memcpy(persisted,pending,pending_len);persisted_len=pending_len;
    return commit_then_error?ESP_FAIL:ESP_OK;
}
void nvs_close(nvs_handle_t h){(void)h;pending_len=0;}

static void check_record(uint64_t expected,const char *text){
    uint8_t out[LH_CONFIG_MAX];uint64_t rev=UINT64_MAX;
    int n=lh_config_load(out,sizeof(out),&rev);
    if(!text){assert(n==0&&rev==0);return;}
    assert(n==(int)strlen(text)&&rev==expected&&!memcmp(out,text,n));
}
static void direct_record(uint64_t rev,const char *text){
    put_revision(persisted,rev);memcpy(persisted+HEADER,text,strlen(text));persisted_len=HEADER+strlen(text);
}
static char reviewed[65];
static int review(int argc,char **argv){
    int result=plan(argc,argv);
    if(candidate)assert(plan_digest(reviewed));
    return result;
}

static void check_registration(void){
    char digest[65], other[65];
    uint64_t next=0;
    char *console_plan[]={"config-plan"};
    char *console_apply[]={"config-apply","9",digest};
    direct_record(9,second);
    confirmed_peer=102;
    const unsigned prior_sets=set_calls;

    assert(lh_config_registration_plan(8,102,1,1,"desk-lamp",digest)==LH_CONFIG_REGISTRATION_STALE_REVISION);
    assert(lh_config_registration_plan(9,101,1,1,"desk-lamp",digest)==LH_CONFIG_REGISTRATION_NOT_CONFIRMED);
    assert(lh_config_registration_plan(9,102,1,1,"lab-lamp",digest)==LH_CONFIG_REGISTRATION_INVALID);
    assert(lh_config_registration_plan(9,102,1,1,"desk-lamp",digest)==LH_CONFIG_REGISTRATION_OK);
    assert(strlen(digest)==64 && set_calls==prior_sets);
    check_record(9,second);
    assert(lh_config_registration_apply(9,digest,102,1,2,&next)==LH_CONFIG_REGISTRATION_STALE_PLAN);
    assert(apply(3,console_apply)==1); // console cannot apply a registration plan
    busy=true;
    assert(lh_config_registration_apply(9,digest,102,1,1,&next)==LH_CONFIG_REGISTRATION_BUSY);
    busy=false;
    assert(lh_config_registration_plan(9,102,1,2,"desk-lamp",other)==LH_CONFIG_REGISTRATION_OK);
    assert(strcmp(digest,other));
    assert(lh_config_registration_apply(9,digest,102,1,1,&next)==LH_CONFIG_REGISTRATION_STALE_PLAN);
    confirmed_peer=0;
    assert(lh_config_registration_apply(9,other,102,1,2,&next)==LH_CONFIG_REGISTRATION_NOT_CONFIRMED);
    assert(set_calls==prior_sets && next==0);

    confirmed_peer=102;
    assert(lh_config_registration_plan(9,102,1,1,"desk-lamp",digest)==LH_CONFIG_REGISTRATION_OK);
    now_us+=CONFIG_PLAN_TTL_US;
    assert(lh_config_registration_apply(9,digest,102,1,1,&next)==LH_CONFIG_REGISTRATION_STALE_PLAN);
    input=first;
    assert(!review(1,console_plan));
    assert(lh_config_registration_plan(9,102,1,1,"desk-lamp",digest)==LH_CONFIG_REGISTRATION_BUSY);
    assert(lh_config_registration_apply(9,reviewed,102,1,1,&next)==LH_CONFIG_REGISTRATION_STALE_PLAN);
    assert(candidate && !registration_node);
    discard();

    assert(lh_config_registration_plan(9,102,1,1,"desk-lamp",digest)==LH_CONFIG_REGISTRATION_OK);
    assert(lh_config_registration_apply(9,digest,102,1,1,&next)==LH_CONFIG_REGISTRATION_OK);
    assert(next==10 && set_calls==prior_sets+1 && !busy);
    uint8_t registered[LH_CONFIG_MAX+1];
    int bytes=lh_config_load(registered,LH_CONFIG_MAX,&next);
    assert(bytes>0 && next==10);
    registered[bytes]=0;
    const char *json=(const char *)registered;
    assert(strstr(json,"\"id\":\"desk-lamp\"") && strstr(json,"\"node\":\"102\""));
    assert(strstr(json,"\"colorProfile\":{\"gamma\":1.7}") && strstr(json,"\"enabled\":false"));
    assert(lh_config_registration_apply(9,digest,102,1,1,&next)==LH_CONFIG_REGISTRATION_STALE_PLAN);
}

static void check_remote(void){
    char reply[256],digest[65];
    const uint8_t *data=(const uint8_t*)first;
    direct_record(10,second);
    size_t n=strlen(first);
    unsigned writes=set_calls;
    assert(!lh_remote_plan(10,data,n-1,reply));
    assert(!lh_remote_plan(9,data,n,reply));
    assert(lh_remote_plan(10,(const uint8_t*)second,strlen(second),reply));
    assert(strstr(reply,"\"changed\":false") && !candidate);
    busy=true;
    assert(lh_remote_plan(10,data,n,reply) && plan_digest(digest));
    assert(strstr(reply,"\"diff.colorProfile\":true") && strstr(reply,digest));
    assert(!lh_remote_apply(10,digest) && candidate);
    busy=false;
    char *args[]={"config-apply","10",digest};
    assert(apply(3,args) && candidate);
    assert(!lh_remote_apply(9,digest) && !lh_remote_apply(10,"wrong"));
    now_us+=CONFIG_PLAN_TTL_US;
    assert(!lh_remote_apply(10,digest));
    assert(lh_remote_plan(10,data,n,reply));
    boot_ready=false;
    assert(!lh_remote_apply(10,digest) && !busy && set_calls==writes);
    boot_ready=true;
    assert(lh_remote_plan(10,data,n,reply));
    assert(lh_remote_apply(10,digest) && !busy && !candidate && set_calls==writes+1);
    assert(!lh_remote_apply(10,digest));
    check_record(11,first);
}

int main(void){
    char *plan_args[]={"config-plan"};
    char *apply0[]={"config-apply","0",reviewed},*apply1[]={"config-apply","1",reviewed},*apply2[]={"config-apply","2",reviewed};
    char *maxrev[]={"config-apply","18446744073709551615",reviewed};
    char *status_args[]={"config-plan-status"},*cancel_args[]={"config-cancel"};
    uint8_t hash[32];static const uint8_t expected_hash[32]={
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
    assert(lh_plan_digest((const uint8_t*)"abc",3,hash)&&!memcmp(hash,expected_hash,32));
    init_ok=false;lh_config_register_console();input=first;assert(review(1,plan_args)==1&&!hidden_calls&&!persisted_len);
    assert(!lh_config_inventory_ready());
    init_ok=true;lh_config_register_console();check_record(0,NULL);
    assert(lh_config_inventory_ready());
    assert(acquire_config());
    assert(!lh_config_inventory_ready());
    release_config();
    busy=true;assert(review(1,plan_args)==1&&!hidden_calls);busy=false;
    input="{\"lamps\":[],\"wheels\":[],\"unknown\":true}";
    assert(review(1,plan_args)==1&&!candidate&&!set_calls);
    input=NULL;assert(review(1,plan_args)==1&&!candidate&&!set_calls);
    input=first;assert(!review(1,plan_args)&&candidate&&candidate_base==0&&!set_calls&&!commit_calls);
    assert(!plan_status(1,status_args)&&candidate);
    assert(!lh_config_inventory_ready());
    assert(apply(3,apply1)==1&&!candidate&&!set_calls); // wrong reviewed revision
    assert(!review(1,plan_args)&&!apply(3,apply0)&&!candidate&&set_calls==1&&commit_calls==1);
    check_record(1,first);
    assert(!review(1,plan_args)&&!candidate&&set_calls==1); // exact no-op
    input=second;assert(!review(1,plan_args)&&candidate&&candidate_base==1);
    // A replacement plan at the same revision cannot reuse a reviewed hash.
    char saved[65];strcpy(saved,reviewed);
    input="{\"lamps\":[],\"wheels\":[]}";
    assert(!review(1,plan_args)&&candidate_base==1&&strcmp(saved,reviewed));
    char *wrong_hash[]={"config-apply","1",saved};
    assert(apply(3,wrong_hash)==1&&!candidate&&set_calls==1);
    input=second;assert(!review(1,plan_args));
    assert(apply(2,apply1)==1&&!candidate&&set_calls==1); // old revision-only form rejected
    assert(!review(1,plan_args));busy=true;
    assert(review(1,plan_args)==1&&!candidate);busy=false;
    assert(!review(1,plan_args));
    now_us+=CONFIG_PLAN_TTL_US-1;assert(plan_live());
    now_us++;assert(!plan_live());assert(!plan_status(1,status_args)&&!candidate);
    assert(apply(3,apply1)==1&&set_calls==1);check_record(1,first);
    assert(!review(1,plan_args));now_us+=CONFIG_PLAN_TTL_US;
    assert(apply(3,apply1)==1&&!candidate&&set_calls==1);
    assert(!review(1,plan_args));now_us--;assert(apply(3,apply1)==1&&!candidate&&set_calls==1); // impossible backward monotonic time
    assert(!review(1,plan_args)&&!cancel(1,cancel_args)&&!candidate&&set_calls==1);
    assert(!review(1,plan_args));busy=true;assert(apply(3,apply1)==1&&!candidate&&set_calls==1);busy=false;
    assert(!review(1,plan_args));direct_record(2,first);assert(apply(3,apply1)==1&&!candidate&&set_calls==1);check_record(2,first);
    // Corruption, size changes and read failures must not erase or stage.
    persisted[0]^=1;assert(review(1,plan_args)==1&&!candidate&&set_calls==1);persisted[0]^=1;
    changed_read_length=true;assert(review(1,plan_args)==1&&!candidate);changed_read_length=false;
    fail_read=true;assert(review(1,plan_args)==1&&!candidate);fail_read=false;
    assert(!review(1,plan_args));candidate[0]='!';assert(apply(3,apply2)==1&&!candidate&&set_calls==1); // revalidate
    assert(!review(1,plan_args));fail_open=true;assert(apply(3,apply2)==1&&!candidate);fail_open=false;
    assert(!review(1,plan_args));fail_set=true;assert(apply(3,apply2)==1&&!candidate&&set_calls==2&&commit_calls==1);fail_set=false;
    check_record(2,first);
    assert(!review(1,plan_args));fail_commit=true;assert(apply(3,apply2)==1&&!candidate&&set_calls==3&&commit_calls==2);fail_commit=false;
    check_record(2,first);
    // A commit error does not promise that the old record is still present.
    // A new plan must inspect the durable revision and cannot retry blindly.
    assert(!review(1,plan_args));commit_then_error=true;assert(apply(3,apply2)==1&&!candidate);commit_then_error=false;
    check_record(3,second);assert(apply(3,apply2)==1);
    input=first;direct_record(UINT64_MAX,second);assert(!review(1,plan_args));assert(apply(3,maxrev)==1&&!candidate);check_record(UINT64_MAX,second);
    direct_record(4,second);
    unsigned writes=set_calls;
    const char address[]="0102030405060708";
    assert(!lh_config_stage_zigbee(3,address,1,1,"desk")&&!candidate);
    assert(!lh_config_stage_zigbee(4,address,1,1,"lab-lamp")&&!candidate);
    assert(lh_config_stage_zigbee(4,address,1,1,"desk")&&candidate);
    assert(!lh_config_stage_zigbee(4,address,1,1,"other")&&candidate);
    assert(strstr((const char *)candidate,"lab-wheel")&&strstr((const char *)candidate,"gamma")&&
           strstr((const char *)candidate,"enabled\":false")&&strstr((const char *)candidate,address));
    assert(writes==set_calls);check_record(4,second);
    char digest[65];assert(plan_digest(digest));
    char *apply4[]={"config-apply","4",digest};
    assert(!apply(3,apply4)&&set_calls==writes+1);
    assert(!lh_config_stage_zigbee(5,address,1,1,"same-device")&&!candidate);
    assert(lh_config_stage_zigbee(5,"1112131415161718",1,3,"socket")&&candidate);
    assert(!cancel(1,cancel_args));
    check_registration();
    check_remote();
    puts("Topology NVS: validation, revisions, digest, TTL, failed commits and confirmed registration passed");
    return 0;
}
