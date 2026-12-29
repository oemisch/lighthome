// Exercise the explicit plaintext observer exception without a real device.
// Everything here, including the topology fingerprint, is synthetic.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../main/lab_observer.c"

static bool allowed=true, online=true, saved_wifi=true, busy;
static bool prompt_ok=true, valid_identity=true, valid_topology=true, change_during_prompt;
static bool commit_fails, read_fails, mismatch_readback;
static unsigned starts, prompts, writes;
static bool extension;
static unsigned expected_probe;
static uint64_t active_revision=7;
static int64_t now_us=100;
static uint8_t topology=0xab;
static uint8_t saved[2048], pending[2048];
static size_t saved_len, pending_len;

int64_t esp_timer_get_time(void){return now_us;}
void lh_wipe(void *p,size_t n){memset(p,0,n);}
bool lh_vault_allows_lab_observer(void){return allowed;}
bool lh_wifi_lab_saved(void){return saved_wifi;}
bool lh_wifi_ready(void){return online;}
bool lh_matter_route_busy(void){return busy;}
bool lh_matter_maintenance_begin(void){
    if(busy)return false;
    busy=true;return true;
}
void lh_matter_maintenance_end(void){assert(busy);busy=false;}
int lh_config_load(uint8_t *out,size_t cap,uint64_t *revision){
    assert(cap>=1);out[0]=topology;*revision=active_revision;return 1;
}
bool lh_config_observer_valid(const uint8_t *data,size_t len,uint64_t local,uint64_t peer){
    assert(len==1&&data[0]==topology);
    return valid_topology&&local==10&&peer==101;
}
bool lh_config_observer_extension(const uint8_t *data,size_t len,uint64_t local,uint64_t peer,
                                  uint64_t added,const uint8_t digest[32]){
    return extension && added==1 && digest[0]==0xab && lh_config_observer_valid(data,len,local,peer);
}
bool lh_plan_digest(const uint8_t *data,size_t len,uint8_t out[32]){
    assert(len>0);memset(out,data[0],32);return true;
}
bool lh_matter_prompt_identity(lh_matter_request_t *r){
    assert(busy);prompts++;
    memset(r->key,0x53,sizeof(r->key));memset(r->ipk,0x64,sizeof(r->ipk));
    r->root_len=1;r->root[0]=1;r->noc_len=1;r->noc[0]=2;
    if(change_during_prompt)active_revision++;
    return prompt_ok;
}
bool lh_matter_validate_identity(const lh_matter_request_t *r){
    return valid_identity&&r->local_node==10&&r->vendor==1234;
}
bool lh_matter_start_saved(const lh_matter_request_t *r){
    assert(!busy&&allowed&&saved_wifi&&valid_topology);
    assert(r->action==14&&r->target_node==active_revision&&r->target_position==expected_probe&&r->local_node==10&&r->peer_node==101);
    assert(r->key[0]==0x53&&r->ipk[0]==0x64&&r->root_len==1&&r->noc_len==1);
    starts++;return true;
}
esp_err_t esp_console_cmd_register(const esp_console_cmd_t *c){assert(c->func);return ESP_OK;}
esp_err_t nvs_open_from_partition(const char *p,const char *n,int mode,nvs_handle_t *h){
    assert(!strcmp(p,"nvs")&&!strcmp(n,"lh_lab_reader"));
    if(mode==NVS_READONLY&&!saved_len)return ESP_ERR_NVS_NOT_FOUND;
    *h=mode;pending_len=saved_len;memcpy(pending,saved,saved_len);return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char *k,void *out,size_t *size){
    assert(h==NVS_READONLY&&!strcmp(k,"single_v1"));
    if(read_fails)return ESP_FAIL;
    if(!saved_len)return ESP_ERR_NVS_NOT_FOUND;
    if(out&&*size<saved_len)return ESP_FAIL;
    if(out){
        memcpy(out,saved,saved_len);
        if(mismatch_readback)((uint8_t*)out)[saved_len-1]^=1;
    }
    *size=saved_len;return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *k,const void *in,size_t size){
    assert(busy&&h==NVS_READWRITE&&!strcmp(k,"single_v1")&&size==sizeof(obs_record_t));
    assert(size<=sizeof(pending));
    writes++;memcpy(pending,in,size);pending_len=size;return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h,const char *k){
    assert(h==NVS_READWRITE&&!strcmp(k,"single_v1"));pending_len=0;return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h){
    assert(h==NVS_READWRITE);
    if(commit_fails)return ESP_FAIL;
    memcpy(saved,pending,pending_len);saved_len=pending_len;return ESP_OK;
}
void nvs_close(nvs_handle_t h){(void)h;}

int main(void){
    char digest[65];
    for(size_t i=0;i<64;i+=2){digest[i]='a';digest[i+1]='b';}
    digest[64]=0;
    char *plan[]={"matter-lab-plan","7","10","101","1234"};
    char *apply[]={"matter-lab-apply","7","10","101","1234",digest};
    char *forget[]={"matter-lab-forget"};
    char *status[]={"matter-lab-status"};

    lh_lab_observer_register_console();
    lh_lab_observer_autostart();
    assert(!starts&&!saved_len);
    assert(observer_apply(6,apply));
    allowed=false;assert(observer_plan(5,plan));allowed=true;
    saved_wifi=false;assert(observer_plan(5,plan));saved_wifi=true;
    valid_topology=false;assert(observer_plan(5,plan));valid_topology=true;
    active_revision++;assert(observer_plan(5,plan));active_revision--;
    busy=true;assert(observer_plan(5,plan));busy=false;
    assert(!observer_plan(5,plan));now_us+=300000001;
    assert(observer_apply(6,apply));
    assert(!observer_plan(5,plan));digest[0]='0';
    assert(observer_apply(6,apply));digest[0]='a';
    assert(observer_apply(6,apply)); // consumed even on a bad fingerprint
    assert(!observer_plan(5,plan));apply[4]="4321";
    assert(observer_apply(6,apply));apply[4]="1234";
    assert(!observer_plan(5,plan));topology++;
    assert(observer_apply(6,apply));topology--;
    assert(!prompts&&!writes&&!busy);

    assert(!observer_plan(5,plan));prompt_ok=false;
    assert(observer_apply(6,apply));prompt_ok=true;
    assert(!observer_plan(5,plan));valid_identity=false;
    assert(observer_apply(6,apply));valid_identity=true;
    assert(!observer_plan(5,plan));change_during_prompt=true;
    assert(observer_apply(6,apply));change_during_prompt=false;active_revision=7;
    assert(!busy&&!writes&&!saved_len);
    assert(!observer_plan(5,plan));commit_fails=true;
    assert(observer_apply(6,apply));commit_fails=false;
    assert(!saved_len&&!busy&&writes==1);

    assert(!observer_plan(5,plan));assert(!observer_apply(6,apply));
    assert(saved_len&&!busy&&!starts&&writes==2);
    assert(observer_plan(5,plan)); // never overwrite
    assert(!observer_status(1,status));
    obs_record_t corrupt;
    memcpy(&corrupt,saved,sizeof(corrupt));
    corrupt.request.action=9;
    memcpy(saved,&corrupt,sizeof(corrupt));lh_lab_observer_autostart();
    corrupt.request.action=14;corrupt.request.peer_node++;
    memcpy(saved,&corrupt,sizeof(corrupt));lh_lab_observer_autostart();
    corrupt.request.peer_node--;
    memcpy(saved,&corrupt,sizeof(corrupt));
    read_fails=true;lh_lab_observer_autostart();read_fails=false;
    saved_len--;lh_lab_observer_autostart();saved_len++;
    active_revision++;lh_lab_observer_autostart();active_revision--;
    topology++;lh_lab_observer_autostart();topology--;
    allowed=false;lh_lab_observer_autostart();allowed=true;
    valid_topology=false;lh_lab_observer_autostart();valid_topology=true;
    saved_wifi=false;lh_lab_observer_autostart();saved_wifi=true;
    assert(!starts&&writes==2);

    // Boot queues the reconnect worker even before association completes.
    online=false;lh_lab_observer_autostart();online=true;
    assert(starts==1);
    char *start[]={"matter-lab-start","7","zigbee"};
    assert(observer_start(3,start)); // no physical targets
    assert(lh_lab_observer_bound(&topology,1,7,10,101));
    assert(!lh_lab_observer_bound(&topology,1,7,10,102));
    active_revision=8;extension=true;
    assert(!lh_lab_observer_bound(&topology,1,9,10,101));
    assert(lh_lab_observer_bound(&topology,1,8,10,101));
    assert(observer_start(3,start)); // stale
    start[1]="8";expected_probe=2;
    assert(!observer_start(3,start));
    assert(starts==2&&writes==2);
    expected_probe=0;
    lh_lab_observer_autostart();
    assert(starts==3&&writes==2);
    extension=false;
    assert(observer_start(2,start)); // changed base
    active_revision=7;
    start[1]="7";start[2]="loopback";expected_probe=1;
    assert(!observer_start(3,start));
    expected_probe=0;
    assert(starts==4&&writes==2);
    busy=true;assert(observer_forget(1,forget));busy=false;
    assert(saved_len);assert(!observer_forget(1,forget));assert(!saved_len);
    lh_lab_observer_autostart();assert(starts==4);
    // A committed but unverifiable record is not an invitation to overwrite.
    assert(!observer_plan(5,plan));mismatch_readback=true;
    assert(observer_apply(6,apply));mismatch_readback=false;
    assert(saved_len&&!busy&&observer_plan(5,plan));
    assert(!observer_forget(1,forget));
    puts("Lab observer: explicit review, stable binding, failed saves, isolated restart and removal passed");
}
