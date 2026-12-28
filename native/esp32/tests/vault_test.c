// Exercise actual firmware vault state machine and record encoding against
// simulated eFuses/NVS/radios and independently implemented real AES-GCM.
#include <assert.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#define lh_config_boot_valid mock_config_boot_valid
#define lh_config_owned_peers_valid mock_config_owned_peers_valid
#include "../main/vault.c"
static bool key_protected=true, second_key=false, wifi=true, radio_busy=false, valid_identity=true;
static bool fail_commit=false,wrong_wifi=false;
static uint64_t revision=7,topology_node=10;
static int64_t clock_us=100;
static unsigned boot_wifi,boot_matter,boot_zigbee,nonce_counter;
static unsigned fail_wifi_starts,fail_matter_starts,fail_zigbee_starts,boot_delay_ms;
static uint8_t device_key_variant;
static envelope_t persisted, pending;
static bool present, pending_present;
static size_t persisted_size,pending_size;
static uint8_t topology_byte='x';
static owned_envelope_t owned_persisted,owned_pending;
static bool owned_present,owned_pending_present;
static size_t owned_size,owned_pending_size;
static const char ssid[]="SYNTHETIC_WIFI";
static const char password[]="SYNTHETIC_PASSPHRASE";
void *lh_alloc(size_t size,size_t align){
    void *result=NULL;if(align<sizeof(void*))align=sizeof(void*);
    return posix_memalign(&result,align,size)==0?result:NULL;
}
void lh_free(void *ptr){free(ptr);}
_Noreturn void lh_abort(void){abort();}
_Noreturn void rust_eh_personality(void){abort();}
esp_err_t esp_console_cmd_register(const esp_console_cmd_t *c){assert(c->func);return ESP_OK;}
int esp_efuse_get_key_purpose(esp_efuse_block_t b){return b==4||(b==5&&second_key)?ESP_EFUSE_KEY_PURPOSE_HMAC_UP:0;}
bool esp_efuse_get_key_dis_read(esp_efuse_block_t b){(void)b;return key_protected;}
bool esp_efuse_get_key_dis_write(esp_efuse_block_t b){(void)b;return key_protected;}
esp_err_t esp_hmac_calculate(hmac_key_id_t id,const void *msg,size_t size,uint8_t *out){
    unsigned char synthetic_key[32]={1,2,3,4,5};synthetic_key[31]=device_key_variant;
    unsigned len=0;assert(id==0);assert(HMAC(EVP_sha256(),synthetic_key,sizeof(synthetic_key),msg,size,out,&len)&&len==32);return ESP_OK;
}
void esp_fill_random(void *out,size_t len){assert(wifi);memset(out,++nonce_counter,len);}
int64_t esp_timer_get_time(void){return clock_us;}
void vTaskDelay(unsigned ticks){assert(ticks==1000||ticks==2000);boot_delay_ms+=ticks;}
bool esp_flash_encryption_enabled(void){return false;}
bool esp_secure_boot_enabled(void){return false;}
void lh_wipe(void *p,size_t n){OPENSSL_cleanse(p,n);}
bool lh_wifi_ready(void){return wifi;}
unsigned lh_wifi_scope(void){return 1;}
static unsigned pair_calls;static uint64_t pair_peer;static uint8_t pair_mode;
bool lh_matter_pair(const lh_matter_request_t *r,const uint8_t issuer[32],uint64_t recover,uint8_t mode){
    assert(r->local_node==20&&issuer[0]==0x44);pair_calls++;pair_peer=recover;pair_mode=mode;radio_busy=true;return true;
}
bool lh_matter_pair_mobile(const lh_matter_request_t *r,const uint8_t issuer[32],const lh_matter_mobile_request_t *request){
    assert(r->scope==1);
    return lh_matter_pair(r,issuer,request->node,request->mode);
}
bool lh_matter_route_busy(void){return radio_busy;}
bool lh_wifi_capture(lh_wifi_credentials_t *c){
    assert(wifi);strcpy(c->ssid,wrong_wifi?"OTHER_SYNTHETIC_WIFI":ssid);strcpy(c->password,password);c->band=1;return true;
}
bool lh_matter_prompt_identity(lh_matter_request_t *r){
    memset(r->key,0x71,sizeof(r->key));memset(r->ipk,0x82,sizeof(r->ipk));
    r->root_len=1;r->noc_len=1;r->root[0]=1;r->noc[0]=2;return true;
}
bool lh_matter_validate_identity(const lh_matter_request_t *r){return valid_identity&&r->local_node==10;}
bool lh_matter_owned_fabric(lh_matter_request_t *r,uint8_t issuer[32],bool create){
    assert(wifi&&!radio_busy);
    if(!create)return valid_identity&&r->local_node==20&&issuer[0]==0x44;
    r->local_node=20;memset(r->key,0x33,sizeof(r->key));memset(issuer,0x44,32);
    r->root_len=1;r->root[0]=1;r->noc_len=1;r->noc[0]=2;r->icac_len=1;r->icac[0]=3;
    return valid_identity;
}
bool lh_wifi_start_saved(const lh_wifi_credentials_t *c){
    assert(!strcmp(c->ssid,ssid)&&!strcmp(c->password,password));boot_wifi++;if(fail_wifi_starts){fail_wifi_starts--;return false;}return true;
}
bool lh_matter_start_saved(const lh_matter_request_t *r){
    assert(r->action==9&&r->target_node==revision&&((r->local_node==10&&r->key[0]==0x71)||(r->local_node==20&&r->key[0]==0x33)));boot_matter++;if(fail_matter_starts){fail_matter_starts--;return false;}return true;
}
esp_err_t lh_zigbee_resume(void){boot_zigbee++;if(fail_zigbee_starts){fail_zigbee_starts--;return ESP_FAIL;}return ESP_OK;}
int lh_config_load(uint8_t *out,size_t cap,uint64_t *rev){assert(cap>=1);out[0]=topology_byte;*rev=revision;return 1;}
bool lh_config_boot_valid(const uint8_t *data,size_t len,uint64_t local,bool *zb){
    assert(len==1&&data[0]==topology_byte);*zb=true;return local==topology_node;
}
static bool owned_topology_confirmed=true;
bool lh_config_owned_peers_valid(const uint8_t *data,size_t len,uint64_t local,const lh_peer_ledger_t *ledger){
    assert(len==1&&data[0]==topology_byte&&local==20&&ledger);return owned_topology_confirmed;
}
esp_err_t nvs_flash_init_partition(const char *p){assert(!strcmp(p,PART));return ESP_OK;}
esp_err_t nvs_open_from_partition(const char *p,const char *n,int mode,nvs_handle_t *h){
    assert(!strcmp(p,PART)&&!strcmp(n,NS));*h=mode;
    pending=persisted;pending_present=present;pending_size=persisted_size;owned_pending=owned_persisted;owned_pending_present=owned_present;owned_pending_size=owned_size;return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char *k,void *out,size_t *size){
    assert(h==NVS_READONLY);
    if(!strcmp(k,OWNED_KEY)){
        if(!owned_present)return ESP_ERR_NVS_NOT_FOUND;
        assert(*size>=owned_size);*size=owned_size;
        memcpy(out,&owned_persisted,*size);return ESP_OK;
    }
    assert(!strcmp(k,KEY));if(!present)return ESP_ERR_NVS_NOT_FOUND;
    assert(*size>=persisted_size);*size=persisted_size;memcpy(out,&persisted,*size);return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *k,const void *in,size_t size){
    assert(h==NVS_READWRITE);
    if(!strcmp(k,OWNED_KEY)){
        assert(size==sizeof(owned_pending));memcpy(&owned_pending,in,size);owned_pending_present=true;owned_pending_size=size;return ESP_OK;
    }
    assert(!strcmp(k,KEY)&&size==sizeof(pending));
    memcpy(&pending,in,size);pending_present=true;pending_size=size;return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h,const char *k){assert(h==NVS_READWRITE&&!strcmp(k,KEY));pending_present=false;return ESP_OK;}
esp_err_t nvs_commit(nvs_handle_t h){assert(h==NVS_READWRITE);if(fail_commit)return ESP_FAIL;persisted=pending;present=pending_present;persisted_size=pending_size;owned_persisted=owned_pending;owned_present=owned_pending_present;owned_size=owned_pending_size;return ESP_OK;}
void nvs_close(nvs_handle_t h){(void)h;}
void mbedtls_gcm_init(mbedtls_gcm_context *c){memset(c,0,sizeof(*c));}
void mbedtls_gcm_free(mbedtls_gcm_context *c){lh_wipe(c,sizeof(*c));}
int mbedtls_gcm_setkey(mbedtls_gcm_context *c,int cipher,const unsigned char *key,unsigned bits){
    assert(cipher==MBEDTLS_CIPHER_ID_AES&&bits==256);memcpy(c->key,key,32);return 0;
}
int mbedtls_gcm_crypt_and_tag(mbedtls_gcm_context *c,int mode,size_t len,
 const unsigned char *iv,size_t ivlen,const unsigned char *aad,size_t aadlen,
 const unsigned char *input,unsigned char *output,size_t taglen,unsigned char *tag){
    assert(mode==MBEDTLS_GCM_ENCRYPT);EVP_CIPHER_CTX *ctx=EVP_CIPHER_CTX_new();int n=0,last=0;
    int ok=ctx&&EVP_EncryptInit_ex(ctx,EVP_aes_256_gcm(),NULL,NULL,NULL)&&
      EVP_CIPHER_CTX_ctrl(ctx,EVP_CTRL_GCM_SET_IVLEN,(int)ivlen,NULL)&&
      EVP_EncryptInit_ex(ctx,NULL,NULL,c->key,iv)&&EVP_EncryptUpdate(ctx,NULL,&n,aad,(int)aadlen)&&
      EVP_EncryptUpdate(ctx,output,&n,input,(int)len)&&n==(int)len&&
      EVP_EncryptFinal_ex(ctx,output+n,&last)&&last==0&&
      EVP_CIPHER_CTX_ctrl(ctx,EVP_CTRL_GCM_GET_TAG,(int)taglen,tag);
    EVP_CIPHER_CTX_free(ctx);return ok?0:-1;
}
int mbedtls_gcm_auth_decrypt(mbedtls_gcm_context *c,size_t len,
 const unsigned char *iv,size_t ivlen,const unsigned char *aad,size_t aadlen,
 const unsigned char *tag,size_t taglen,const unsigned char *input,unsigned char *output){
    EVP_CIPHER_CTX *ctx=EVP_CIPHER_CTX_new();int n=0,last=0;
    int ok=ctx&&EVP_DecryptInit_ex(ctx,EVP_aes_256_gcm(),NULL,NULL,NULL)&&
      EVP_CIPHER_CTX_ctrl(ctx,EVP_CTRL_GCM_SET_IVLEN,(int)ivlen,NULL)&&
      EVP_DecryptInit_ex(ctx,NULL,NULL,c->key,iv)&&EVP_DecryptUpdate(ctx,NULL,&n,aad,(int)aadlen)&&
      EVP_DecryptUpdate(ctx,output,&n,input,(int)len)&&n==(int)len&&
      EVP_CIPHER_CTX_ctrl(ctx,EVP_CTRL_GCM_SET_TAG,(int)taglen,(void*)tag)&&
      EVP_DecryptFinal_ex(ctx,output+n,&last)&&last==0;
    EVP_CIPHER_CTX_free(ctx);return ok?0:-1;
}
static bool contains(const void *hay,size_t len,const char *needle){
    size_t n=strlen(needle);for(size_t i=0;i+n<=len;i++)if(!memcmp((const uint8_t*)hay+i,needle,n))return true;return false;
}
static void legacy_record(credentials_t *c,const uint8_t format[4],const char *domain){
    memset(&persisted,0,sizeof(persisted));
    assert(crypt_record((uint8_t*)&persisted,persisted.ciphertext,c,LEGACY_CREDENTIAL_SIZE,format,domain,true));
    persisted_size=LEGACY_ENVELOPE_SIZE;
}
static char reviewed[65];
static int review(int (*fn)(int,char **),int argc,char **argv){
    int result=fn(argc,argv);
    if(candidate)assert(boot_plan_id(reviewed));
    return result;
}
int main(void){
    char *plan7[]={"boot-plan","7","10","1234"};
    char *apply7[]={"boot-apply","7",reviewed};
    char *rebind8[]={"boot-rebind-plan","8"};
    char *apply8[]={"boot-apply","8",reviewed};
    char *off[]={"boot-disable"};
    lh_vault_register_console();
    lh_vault_autostart();assert(!boot_wifi);
    char *test[]={"vault-self-test"};assert(!self_test(1,test)&&!present);
    key_protected=false;assert(review(plan,4,plan7)==1);key_protected=true;
    second_key=true;assert(review(plan,4,plan7)==1);second_key=false;
    valid_identity=false;assert(review(plan,4,plan7)==1&&!candidate);valid_identity=true;
    assert(!review(plan,4,plan7)&&candidate&&!contains(candidate,sizeof(*candidate),password)&&!present);
    char saved_id[65];strcpy(saved_id,reviewed);
    // Even identical credentials freshly sealed at the same revision have
    // a distinct opaque plan ID. Old approval cannot apply the replacement.
    assert(!review(plan,4,plan7)&&strcmp(saved_id,reviewed));
    char *stale_id[]={"boot-apply","7",saved_id};
    assert(apply(3,stale_id)==1&&!present&&!candidate);
    assert(!review(plan,4,plan7));assert(apply(2,apply7)==1&&!present&&!candidate);
    assert(!review(plan,4,plan7));
    char *status_args[]={"boot-plan-status"};
    assert(!plan_status(1,status_args)&&candidate);
    clock_us+=PLAN_TTL_US;assert(apply(3,apply7)==1&&!present&&!candidate);
    assert(!review(plan,4,plan7));clock_us--;assert(apply(3,apply7)==1&&!present&&!candidate);
    assert(!review(plan,4,plan7));candidate->ciphertext[0]^=1;
    assert(apply(3,apply7)==1&&!present&&!candidate);
    assert(!review(plan,4,plan7));clock_us+=PLAN_TTL_US;
    assert(!plan_status(1,status_args)&&!candidate);
    assert(!review(plan,4,plan7));fail_commit=true;assert(apply(3,apply7)==1&&!present);fail_commit=false;
    assert(!review(plan,4,plan7));assert(!apply(3,apply7)&&present);
    assert(!contains(&persisted,sizeof(persisted),ssid)&&!contains(&persisted,sizeof(persisted),password));
    envelope_t saved=persisted;
    // The old record is decryptable but its origin cannot be authenticated.
    // It may be explicitly reauthorized, never silently armed or erased.
    credentials_t legacy={0};assert(load(&legacy)==BOOT_IMPORTED);
    legacy_record(&legacy,legacy_magic,legacy_label);
    lh_wipe(&legacy,sizeof(legacy));
    assert(load(&legacy)==BOOT_LEGACY);
    lh_vault_autostart();assert(!boot_wifi);
    assert(review(rebind,2,rebind8)==1&&!candidate&&present);
    assert(!review(plan,4,plan7)&&!apply(3,apply7)&&load(&legacy)==BOOT_IMPORTED);
    legacy_record(&legacy,imported_v2_magic,imported_v2_label);
    assert(load(&legacy)==BOOT_LEGACY);
    lh_vault_autostart();assert(!boot_wifi);
    assert(!review(plan,4,plan7)&&!apply(3,apply7)&&load(&legacy)==BOOT_IMPORTED);
    lh_wipe(&legacy,sizeof(legacy));saved=persisted;
    // Even an otherwise valid topology with the same revision cannot
    // replace the one authorized by a sealed boot record or staged plan.
    topology_byte='y';lh_vault_autostart();assert(!boot_wifi);
    topology_byte='x';assert(!review(plan,4,plan7));
    topology_byte='y';assert(apply(3,apply7)==1&&!candidate&&!memcmp(&saved,&persisted,sizeof(saved)));
    topology_byte='x';
    char *create[]={"fabric-create","1234"};
    owned_t owned={0};
    wifi=false;assert(fabric_create(2,create)==1&&!owned_present);wifi=true;
    key_protected=false;assert(fabric_create(2,create)==1&&!owned_present);key_protected=true;
    fail_commit=true;assert(fabric_create(2,create)==1&&!owned_present);fail_commit=false;
    assert(!fabric_create(2,create)&&owned_present&&owned_load(&owned)==1&&owned.matter.local_node==20&&owned.issuer[0]==0x44);
    owned_envelope_t owned_saved=owned_persisted;
    assert(fabric_create(2,create)==1&&!memcmp(&owned_saved,&owned_persisted,sizeof(owned_saved)));
    assert(!memcmp(&saved,&persisted,sizeof(saved)));
    char *owned7[]={"boot-plan-owned","7"};
    topology_node=20;assert(review(plan_owned,2,owned7)==1&&!candidate&&!memcmp(&saved,&persisted,sizeof(saved)));topology_node=10;
    owned_persisted.header[16]^=1;assert(owned_load(&owned)==-1&&owned.issuer[0]==0);
    assert(fabric_create(2,create)==1);owned_persisted=owned_saved;
    device_key_variant=1;assert(owned_load(&owned)==-1);device_key_variant=0;
    assert(owned_load(&owned)==1);
    // Simulate issuer-only LHF1 record, which predates all board issuance.
    // Read without writing; first durable reservation atomically upgrades to LHF2.
    assert(owned.peers.count==0);
    memset(&owned_persisted,0,sizeof(owned_persisted));
    assert(crypt_record(owned_persisted.header,owned_persisted.ciphertext,&owned,sizeof(owned_v1_t),
        owned_v1_magic,owned_v1_label,true));
    owned_size=32+sizeof(owned_v1_t);
    assert(owned_load(&owned)==1&&owned.peers.count==0&&owned_size==1400);
    const uint8_t wrong_root[]={9},root[]={1};
    assert(!lh_vault_peer_reserve(20,wrong_root,1,1,1));
    assert(!lh_vault_peer_reserve(21,root,1,1,1));
    fail_commit=true;assert(!lh_vault_peer_reserve(20,root,1,1,1));fail_commit=false;
    assert(owned_load(&owned)==1&&owned.peers.count==0&&owned_size==1400);
    assert(lh_vault_peer_reserve(20,root,1,1234,5678)==1&&owned_size==sizeof(owned_persisted));
    assert(lh_vault_peer_reserve(20,root,1,1234,5678)==2);
    assert(!lh_vault_peer_transition(20,root,1,1,LH_PEER_CONFIRMED));
    assert(lh_vault_peer_transition(20,root,1,1,LH_PEER_COMPLETION_PENDING));
    fail_commit=true;assert(!lh_vault_peer_transition(20,root,1,1,LH_PEER_CONFIRMED));fail_commit=false;
    assert(owned_load(&owned)==1&&owned.peers.count==2&&
        owned.peers.entries[0].state==LH_PEER_COMPLETION_PENDING&&owned.peers.entries[1].state==LH_PEER_RESERVED);
    lh_peer_entry_t entry={0};
    assert(lh_vault_peer_lookup(20,root,1,1,&entry)&&entry.state==LH_PEER_COMPLETION_PENDING&&entry.vid==1234&&entry.pid==5678);
    assert(!lh_vault_peer_lookup(20,wrong_root,1,1,&entry)&&entry.node==0);
    assert(!lh_vault_peer_lookup(20,root,1,99,&entry)&&entry.node==0);
    assert(lh_vault_peer_lookup(20,root,1,2,&entry)&&entry.state==LH_PEER_RESERVED);
    char *inspect_pending[]={"fabric-inspect","1"},*inspect_reserved[]={"fabric-inspect","2"};
    char *reconcile_pending[]={"fabric-reconcile","1"},*reconcile_reserved[]={"fabric-reconcile","2"};
    assert(fabric_pair(2,inspect_pending)==1&&pair_calls==0);
    assert(fabric_pair(2,inspect_reserved)==1&&pair_calls==0);
    assert(fabric_pair(2,reconcile_reserved)==1&&pair_calls==0);
    assert(fabric_pair(2,reconcile_pending)==0&&pair_calls==1&&pair_peer==1&&pair_mode==0);
    // Accepting an asynchronous job is not peer confirmation. The caller's
    // owned record is freed; state remains pending until worker persists it.
    assert(radio_busy&&lh_vault_peer_lookup(20,root,1,1,&entry)&&entry.state==LH_PEER_COMPLETION_PENDING);
    assert(fabric_pair(2,reconcile_pending)==1&&pair_calls==1);
    radio_busy=false;

    assert(lh_vault_peer_transition(20,root,1,1,LH_PEER_CONFIRMED));
    assert(lh_vault_peer_lookup(20,root,1,1,&entry)&&entry.state==LH_PEER_CONFIRMED);
    assert(fabric_pair(2,reconcile_pending)==1&&pair_calls==1);
    assert(fabric_pair(2,inspect_pending)==0&&pair_calls==2&&pair_peer==1&&pair_mode==3);
    assert(radio_busy&&fabric_pair(2,inspect_pending)==1&&pair_calls==2);radio_busy=false;
    wifi=false;assert(fabric_pair(2,inspect_pending)==1&&pair_calls==2);wifi=true;

    assert(lh_vault_peer_reserve(20,root,1,1234,5678)==3);
    assert(owned_load(&owned)==1&&owned.peers.count==3&&owned.issuer[0]==0x44);
    // Fill the encrypted ledger through actual reservations, including
    // skipping the local node. Further pairing must refuse before prompting
    // or scheduling a worker; confirmed-peer inventory remains available.
    for(unsigned i=4;i<=LH_PEER_CAP;i++){
        uint64_t expected=i>=20?i+1:i;
        assert(lh_vault_peer_reserve(20,root,1,1234,5678)==expected);
    }
    assert(owned_load(&owned)==1&&owned.peers.count==LH_PEER_CAP);
    assert(!lh_vault_peer_reserve(20,root,1,1234,5678));
    char *new_pair[]={"fabric-pair"};
    assert(fabric_pair(1,new_pair)==1&&pair_calls==2&&!radio_busy);
    assert(fabric_pair(2,inspect_pending)==0&&pair_calls==3&&radio_busy);radio_busy=false;
    assert(!memcmp(&saved,&persisted,sizeof(saved))); // boot record untouched
    lh_wipe(&owned,sizeof(owned));
    // Unauthenticated data, lost key and changed topology must never start radios.
    persisted.tag[0]^=1;lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    persisted.ciphertext[0]^=1;lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    persisted.nonce[0]^=1;lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    persisted.magic[3]='1';lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    device_key_variant=1;lh_vault_autostart();assert(!boot_wifi);device_key_variant=0;
    key_protected=false;lh_vault_autostart();assert(!boot_wifi);key_protected=true;
    assert(!review(plan,4,plan7));revision=8;assert(apply(3,apply7)==1&&present&&!memcmp(&saved,&persisted,sizeof(saved)));
    lh_vault_autostart();assert(!boot_wifi);
    assert(!review(rebind,2,rebind8)&&!apply(3,apply8)&&memcmp(saved.nonce,persisted.nonce,sizeof(saved.nonce)));
    // AP not yet ready at boot: driver and reconnecting controller still start.
    wifi=false;lh_vault_autostart();assert(boot_wifi==1&&boot_matter==1&&boot_zigbee==1);
    // Transient startup allocation failures recover without an AP or any
    // changes to the authenticated boot record. A permanently failing driver
    // never starts either radio consumer, and must return to the console.
    envelope_t boot_record=persisted;
    fail_wifi_starts=2;fail_zigbee_starts=1;fail_matter_starts=2;
    lh_vault_autostart();
    assert(boot_wifi==4&&boot_zigbee==3&&boot_matter==4&&boot_delay_ms==7000);
    assert(!memcmp(&boot_record,&persisted,sizeof(boot_record)));
    fail_wifi_starts=3;
    lh_vault_autostart();
    assert(boot_wifi==7&&boot_zigbee==3&&boot_matter==4&&boot_delay_ms==10000);
    fail_zigbee_starts=3;fail_matter_starts=3;
    lh_vault_autostart();
    assert(boot_wifi==8&&boot_zigbee==6&&boot_matter==7&&boot_delay_ms==16000);
    assert(!memcmp(&boot_record,&persisted,sizeof(boot_record)));
    assert(!disable(1,off)&&!present&&owned_present);lh_vault_autostart();assert(boot_wifi==8);
    wifi=true;topology_node=20;
    char *owned8[]={"boot-plan-owned","8"};
    owned_topology_confirmed=false;
    assert(review(plan_owned,2,owned8)==1&&!candidate&&!present);
    owned_topology_confirmed=true;assert(!review(plan_owned,2,owned8));
    owned_topology_confirmed=false;assert(apply(3,apply8)==1&&!present);
    owned_topology_confirmed=true;assert(!review(plan_owned,2,owned8));
    owned_present=false;assert(apply(3,apply8)==1&&!present);owned_present=true;
    assert(!review(plan_owned,2,owned8));owned_persisted.header[16]^=1;
    assert(apply(3,apply8)==1&&!present);owned_persisted.header[16]^=1;
    owned_topology_confirmed=true;assert(!review(plan_owned,2,owned8)&&!apply(3,apply8)&&present);
    credentials_t check;assert(load(&check)==BOOT_OWNED&&check.matter.local_node==20&&check.matter.key[0]==0x33);
    lh_wipe(&check,sizeof(check));
    char *start8[]={"boot-start","8"},*start7[]={"boot-start","7"};
    unsigned prior=boot_matter;
    assert(boot_start(2,start7)==1&&boot_matter==prior);
    wrong_wifi=true;assert(boot_start(2,start8)==1&&boot_matter==prior);wrong_wifi=false;
    owned_topology_confirmed=false;assert(boot_start(2,start8)==1&&boot_matter==prior);owned_topology_confirmed=true;
    topology_byte='y';assert(boot_start(2,start8)==1&&boot_matter==prior);topology_byte='x';
    radio_busy=true;assert(boot_start(2,start8)==1&&boot_matter==prior);radio_busy=false;
    // No implicit downgrade on missing, corrupt or substituted issuer.
    unsigned prior_wifi=boot_wifi,prior_zigbee=boot_zigbee;
    topology_node=10;
    char *import8[]={"boot-plan","8","10","1234"};
    assert(review(plan,4,import8)==1&&!candidate&&present);
    topology_node=20;
    envelope_t owned_boot_saved=persisted;
    owned_present=false;
    assert(boot_start(2,start8)==1&&review(rebind,2,rebind8)==1&&boot_matter==prior);
    lh_vault_autostart();assert(boot_wifi==prior_wifi&&boot_zigbee==prior_zigbee);
    owned_present=true;owned_persisted.header[16]^=1;
    assert(boot_start(2,start8)==1&&review(rebind,2,rebind8)==1&&boot_matter==prior);
    lh_vault_autostart();assert(boot_wifi==prior_wifi);
    owned_persisted.header[16]^=1;
    owned_envelope_t original_issuer=owned_persisted;
    assert(owned_load(&owned)==1);owned.matter.key[0]^=1;
    assert(owned_save(&owned)&&boot_start(2,start8)==1&&boot_matter==prior);
    owned_persisted=original_issuer;lh_wipe(&owned,sizeof(owned));
    memcpy(persisted.magic,imported_magic,4);
    assert(load(&check)==-1&&boot_start(2,start8)==1);persisted=owned_boot_saved;
    assert(!memcmp(&persisted,&owned_boot_saved,sizeof(persisted)));
    // A genuine legacy owned record needs explicit plan/apply and keeps
    // the same identity and authenticated peer ledger.
    assert(load(&check)==BOOT_OWNED);legacy_record(&check,owned_boot_v2_magic,owned_boot_v2_label);
    lh_wipe(&check,sizeof(check));lh_vault_autostart();assert(boot_wifi==prior_wifi);
    assert(review(rebind,2,rebind8)==1&&boot_start(2,start8)==1);
    assert(!review(plan_owned,2,owned8)&&!apply(3,apply8)&&load(&check)==BOOT_OWNED);
    lh_wipe(&check,sizeof(check));
    assert(!memcmp(&owned_persisted,&original_issuer,sizeof(original_issuer)));
    assert(!boot_start(2,start8)&&boot_matter==prior+1);
    puts("Vault host: real AES-GCM envelope, wrong tag/key, expiry, failed commit, stale revision, rebind, offline boot and bounded startup retry, issuer upgrade, durable peer reservations, authenticated boot origin, exact plan ID, authenticated topology hash and legacy reauthorization passed");
}
