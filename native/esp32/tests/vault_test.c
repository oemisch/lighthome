// Exercise actual firmware vault state machine and record encoding against
// simulated eFuses/NVS/radios and independently implemented real AES-GCM.
#include <assert.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#define lh_config_passive_valid mock_config_passive_valid
#define lh_config_boot_valid mock_config_boot_valid
#define lh_config_owned_peers_valid mock_config_owned_peers_valid
#define LIGHTHOME_HUB_BOOT_LAB 1
#include "../main/vault.c"
#include "../main/homekit_store.c"
static bool key_protected=true, second_key=false, wifi=true, radio_busy=false, valid_identity=true;
static bool fail_commit=false,wrong_wifi=false;
static uint64_t revision=7,topology_node=10;
static int64_t clock_us=100;
static unsigned boot_wifi,boot_matter,boot_zigbee,nonce_counter;
static unsigned boot_lab_wifi;
static unsigned fail_wifi_starts,fail_matter_starts,fail_zigbee_starts,boot_delay_ms;
static uint8_t device_key_variant;
static envelope_t persisted, pending;
static uint8_t bridge[BRIDGE_MAX+32],bridge_pending[BRIDGE_MAX+32];
static size_t bridge_size,bridge_pending_size;
static uint8_t probe[BRIDGE_MAX+32],probe_pending[BRIDGE_MAX+32];
static uint8_t accessory[BRIDGE_MAX+32],accessory_pending[BRIDGE_MAX+32];
static size_t probe_size,probe_pending_size;
static size_t accessory_size,accessory_pending_size;
static gateway_envelope_t gateway,gateway_pending;
static size_t gateway_size,gateway_pending_size;
static bool cancel_gateway;
static envelope_t successor,successor_pending;
static size_t successor_size,successor_pending_size;
static uint8_t admin[64],admin_pending[64];
static size_t admin_size,admin_pending_size;
static uint8_t hap[BRIDGE_MAX+32],hap_pending[BRIDGE_MAX+32];
static size_t hap_size,hap_pending_size;

static uint8_t claim[BRIDGE_MAX+32],claim_pending[BRIDGE_MAX+32];
static size_t claim_size,claim_pending_size;

static uint8_t enroll[BRIDGE_MAX+32],enroll_pending[BRIDGE_MAX+32];
static size_t enroll_size,enroll_pending_size;
typedef struct { uint8_t data[BRIDGE_MAX+32]; size_t size; } test_slot_t;
static test_slot_t extra[7],writes[7];
static bool fail_phone_profile;
static int owner_index(const char *k){
    if(!strcmp(k,owner_slot.key))return 0;
    if(!strcmp(k,floor_slot.key))return 1;
    if(!strcmp(k,revoke_slot.key))return 2;
    if(!strcmp(k,phone_slot.key))return 3;
    if(!strcmp(k,phone_time.key))return 4;
    if(!strcmp(k,phone_revoked.key))return 5;
    if(!strcmp(k,power_slot.key))return 6;
    return -1;
}
static bool valid_admin;
bool lh_hidden_input(const char *prompt,char *out,size_t cap){
    if(!strcmp(prompt,"Admin PSK")){
        assert(cap==65);
        for(unsigned i=0;i<32;i++)snprintf(out+i*2,3,"%02x",valid_admin?i:0);
        return true;
    }
    if(!strcmp(prompt,"Gateway identity")){assert(cap==129);strcpy(out,"synthetic_id");return true;}
    assert(!strcmp(prompt,"Gateway PSK")&&cap==65);
    if(cancel_gateway)return false;
    strcpy(out,"synthetic_generated_key");
    return true;
}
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
bool lh_matter_maintenance_begin(void){
    if(radio_busy)return false;
    radio_busy=true;
    return true;
}
void lh_matter_maintenance_end(void){assert(radio_busy);radio_busy=false;}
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
void lh_wifi_lab_autostart(void){boot_lab_wifi++;}
bool lh_matter_start_saved(const lh_matter_request_t *r){
    if(r->target_position==3)assert(r->peer_node==30&&r->target_profile==1&&r->local_node==10);
    assert(r->action==9&&r->target_node==revision&&((r->local_node==10&&r->key[0]==0x71)||(r->local_node==20&&r->key[0]==0x33)));boot_matter++;if(fail_matter_starts){fail_matter_starts--;return false;}return true;
}
esp_err_t lh_zigbee_resume(void){boot_zigbee++;if(fail_zigbee_starts){fail_zigbee_starts--;return ESP_FAIL;}return ESP_OK;}
int lh_config_load(uint8_t *out,size_t cap,uint64_t *rev){assert(cap>=1);out[0]=topology_byte;*rev=revision;return 1;}
bool lh_config_boot_valid(const uint8_t *data,size_t len,uint64_t local,bool *zb){
    assert(len==1&&data[0]==topology_byte);*zb=true;return local==topology_node;
}
bool lh_config_passive_valid(const uint8_t *data,size_t len,uint64_t local,uint64_t node){
    assert(len==1&&data[0]==topology_byte);
    return local==10 && node==30;
}
static bool owned_topology_confirmed=true;
bool lh_config_owned_peers_valid(const uint8_t *data,size_t len,uint64_t local,const lh_peer_ledger_t *ledger){
    assert(len==1&&data[0]==topology_byte&&local==20&&ledger);return owned_topology_confirmed;
}
esp_err_t nvs_flash_init_partition(const char *p){assert(!strcmp(p,PART));return ESP_OK;}
esp_err_t nvs_open_from_partition(const char *p,const char *n,int mode,nvs_handle_t *h){
    assert(!strcmp(p,PART)&&!strcmp(n,NS));*h=mode;
    memcpy(writes,extra,sizeof extra);
    memcpy(hap_pending,hap,hap_size);hap_pending_size=hap_size;
    memcpy(claim_pending,claim,claim_size);claim_pending_size=claim_size;
    memcpy(enroll_pending,enroll,enroll_size);enroll_pending_size=enroll_size;
    successor_pending=successor;successor_pending_size=successor_size;
    memcpy(admin_pending,admin,admin_size);admin_pending_size=admin_size;
    gateway_pending=gateway;gateway_pending_size=gateway_size;
    memcpy(probe_pending,probe,probe_size);probe_pending_size=probe_size;
    memcpy(accessory_pending,accessory,accessory_size);accessory_pending_size=accessory_size;
    memcpy(bridge_pending,bridge,bridge_size);bridge_pending_size=bridge_size;
    pending=persisted;pending_present=present;pending_size=persisted_size;owned_pending=owned_persisted;owned_pending_present=owned_present;owned_pending_size=owned_size;return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char *k,void *out,size_t *size){
    int i=owner_index(k);
    if(i>=0){
        if(!extra[i].size)return ESP_ERR_NVS_NOT_FOUND;
        if(out && *size<extra[i].size)return ESP_FAIL;
        if(out)memcpy(out,extra[i].data,extra[i].size);
        *size=extra[i].size;
        return ESP_OK;
    }
    if(!strcmp(k,HOMEKIT_KEY)){
        if(!hap_size)return ESP_ERR_NVS_NOT_FOUND;
        if(out && *size<hap_size)return ESP_FAIL;
        if(out)memcpy(out,hap,hap_size);
        *size=hap_size;return ESP_OK;
    }
    if(!strcmp(k,claim_slot.key)){
        if(!claim_size)return ESP_ERR_NVS_NOT_FOUND;
        if(out && *size<claim_size)return ESP_FAIL;
        if(out)memcpy(out,claim,claim_size);
        *size=claim_size;return ESP_OK;
    }
    if(!strcmp(k,pending_slot.key)){
        if(!enroll_size)return ESP_ERR_NVS_NOT_FOUND;
        if(out && *size<enroll_size)return ESP_FAIL;
        if(out)memcpy(out,enroll,enroll_size);
        *size=enroll_size;return ESP_OK;
    }
    if(!strcmp(k,admin_slot.key)){
        if(!admin_size)return ESP_ERR_NVS_NOT_FOUND;
        if(out){assert(*size>=admin_size);memcpy(out,admin,admin_size);}
        *size=admin_size;return ESP_OK;
    }
    if(!strcmp(k,NEXT_KEY)){
        if(!successor_size)return ESP_ERR_NVS_NOT_FOUND;
        assert(*size>=successor_size);
        memcpy(out,&successor,successor_size);*size=successor_size;return ESP_OK;
    }
    if(!strcmp(k,PROBE_KEY)){
        assert(h==NVS_READONLY || (h==NVS_READWRITE && !out));
        if(!probe_size)return ESP_ERR_NVS_NOT_FOUND;
        if(out && *size<probe_size)return ESP_FAIL;
        if(out)memcpy(out,probe,probe_size);
        *size=probe_size;return ESP_OK;
    }
    if(!strcmp(k,ACCESSORY_KEY)){
        assert(h==NVS_READONLY || (h==NVS_READWRITE && !out));
        if(!accessory_size)return ESP_ERR_NVS_NOT_FOUND;
        if(out && *size<accessory_size)return ESP_FAIL;
        if(out)memcpy(out,accessory,accessory_size);
        *size=accessory_size;return ESP_OK;
    }
    assert(h==NVS_READONLY);
    if(!strcmp(k,GATEWAY_KEY)){
        if(!gateway_size)return ESP_ERR_NVS_NOT_FOUND;
        if(out){assert(*size>=gateway_size);memcpy(out,&gateway,gateway_size);}
        *size=gateway_size;return ESP_OK;
    }
    if(!strcmp(k,BRIDGE_KEY)){
        if(!bridge_size)return ESP_ERR_NVS_NOT_FOUND;
        if(*size<bridge_size)return ESP_FAIL;
        *size=bridge_size;memcpy(out,bridge,bridge_size);return ESP_OK;
    }
    if(!strcmp(k,OWNED_KEY)){
        if(!owned_present)return ESP_ERR_NVS_NOT_FOUND;
        assert(*size>=owned_size);*size=owned_size;
        memcpy(out,&owned_persisted,*size);return ESP_OK;
    }
    assert(!strcmp(k,KEY));if(!present)return ESP_ERR_NVS_NOT_FOUND;
    assert(*size>=persisted_size);*size=persisted_size;memcpy(out,&persisted,*size);return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *k,const void *in,size_t size){
    int i=owner_index(k);
    if(i>=0){
        if(fail_phone_profile && i==3)return ESP_FAIL;
        assert(size<=sizeof writes[i].data);
        memcpy(writes[i].data,in,size);
        writes[i].size=size;
        return ESP_OK;
    }
    assert(h==NVS_READWRITE);
    if(!strcmp(k,HOMEKIT_KEY)){
        assert(size<=sizeof(hap_pending));
        memcpy(hap_pending,in,size);hap_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,claim_slot.key)){
        assert(size<=sizeof(claim_pending));
        memcpy(claim_pending,in,size);claim_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,pending_slot.key)){
        assert(size<=sizeof(enroll_pending));
        memcpy(enroll_pending,in,size);enroll_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,admin_slot.key)){
        assert(!admin_size && size==sizeof(admin_pending));
        memcpy(admin_pending,in,size);admin_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,NEXT_KEY)){
        assert(size==sizeof(successor_pending));
        memcpy(&successor_pending,in,size);successor_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,GATEWAY_KEY)){
        assert(!gateway_size&&size==sizeof(gateway_pending));
        memcpy(&gateway_pending,in,size);gateway_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,PROBE_KEY)){
        assert(!probe_size && size<=sizeof(probe_pending));
        memcpy(probe_pending,in,size);probe_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,ACCESSORY_KEY)){
        assert(!accessory_size && size<=sizeof(accessory_pending));
        memcpy(accessory_pending,in,size);accessory_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,BRIDGE_KEY)){
        assert(size<=sizeof(bridge_pending));memcpy(bridge_pending,in,size);
        bridge_pending_size=size;return ESP_OK;
    }
    if(!strcmp(k,OWNED_KEY)){
        assert(size==sizeof(owned_pending));memcpy(&owned_pending,in,size);owned_pending_present=true;owned_pending_size=size;return ESP_OK;
    }
    assert(!strcmp(k,KEY)&&size==sizeof(pending));
    memcpy(&pending,in,size);pending_present=true;pending_size=size;return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h,const char *k){
    assert(h==NVS_READWRITE);
    if(!strcmp(k,power_slot.key)){
        if(!extra[6].size)return ESP_ERR_NVS_NOT_FOUND;
        writes[6].size=0;
        return ESP_OK;
    }
    if(!strcmp(k,PROBE_KEY)){
        if(!probe_size)return ESP_ERR_NVS_NOT_FOUND;
        probe_pending_size=0;return ESP_OK;
    }
    if(!strcmp(k,NEXT_KEY)){
        if(!successor_size)return ESP_ERR_NVS_NOT_FOUND;
        successor_pending_size=0;return ESP_OK;
    }
    assert(!strcmp(k,KEY));pending_present=false;return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h){assert(h==NVS_READWRITE);if(fail_commit)return ESP_FAIL;
    memcpy(extra,writes,sizeof extra);
    memcpy(hap,hap_pending,hap_pending_size);hap_size=hap_pending_size;
    memcpy(claim,claim_pending,claim_pending_size);claim_size=claim_pending_size;
    memcpy(enroll,enroll_pending,enroll_pending_size);enroll_size=enroll_pending_size;
    memcpy(admin,admin_pending,admin_pending_size);admin_size=admin_pending_size;
    successor=successor_pending;successor_size=successor_pending_size;
    memcpy(probe,probe_pending,probe_pending_size);probe_size=probe_pending_size;
    memcpy(accessory,accessory_pending,accessory_pending_size);accessory_size=accessory_pending_size;
    gateway=gateway_pending;gateway_size=gateway_pending_size;memcpy(bridge,bridge_pending,bridge_pending_size);bridge_size=bridge_pending_size;persisted=pending;present=pending_present;persisted_size=pending_size;owned_persisted=owned_pending;owned_present=owned_pending_present;owned_size=owned_pending_size;return ESP_OK;}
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
static void test_bridge_store(void){
    uint8_t data[128]={0},out[128];
    memset(data,0x6a,sizeof(data));
    assert(lh_bridge_vault_load(out,sizeof(out))==0);
    key_protected=false;
    assert(lh_bridge_vault_load(out,sizeof(out))<0&&!lh_bridge_vault_save(data,sizeof(data)));
    key_protected=true;
    wifi=false;assert(!lh_bridge_vault_save(data,sizeof(data)));wifi=true;
    assert(lh_bridge_vault_save(data,sizeof(data))&&!present&&!owned_present);
    assert(memcmp(bridge+32,data,sizeof(data)));
    assert(lh_bridge_vault_load(out,sizeof(out))==128&&!memcmp(data,out,sizeof(data)));
    assert(lh_bridge_vault_load(out,64)<0);
    fail_commit=true;assert(!lh_bridge_vault_save(data,64));fail_commit=false;
    assert(lh_bridge_vault_load(out,sizeof(out))==128);
    bridge[50]^=1;assert(lh_bridge_vault_load(out,sizeof(out))<0);bridge[50]^=1;
    for(size_t i=0;i<sizeof(out);i++)assert(out[i]==0);
    device_key_variant++;assert(lh_bridge_vault_load(out,sizeof(out))<0);device_key_variant--;
    assert(lh_bridge_vault_load(out,sizeof(out))==128);
}
static void test_accessory(void){
    uint8_t data[2400],out[2400];
    memset(data,0x6d,sizeof(data));
    assert(lh_accessory_load(out,sizeof(out))==0);
    fail_commit=true;
    assert(!lh_accessory_create(data,sizeof(data)) && !accessory_size);
    fail_commit=false;
    assert(!atomic_flag_test_and_set(&accessory_busy));
    assert(!lh_accessory_create(data,sizeof(data)));
    atomic_flag_clear(&accessory_busy);
    assert(lh_accessory_create(data,sizeof(data)));
    assert(memcmp(accessory+32,data,sizeof(data)));
    assert(!lh_accessory_create(data,sizeof(data)));
    assert(lh_accessory_load(out,sizeof(out))==sizeof(data) && !memcmp(out,data,sizeof(out)));
    assert(!crypt_record(accessory,accessory+32,out,sizeof(out),accessory_slot.magic,bridge_slot.domain,false));
    device_key_variant++;
    assert(lh_accessory_load(out,sizeof(out))==-1);
    device_key_variant--;
    accessory[64]^=1;
    assert(lh_accessory_load(out,sizeof(out))==-1 && !lh_accessory_create(data,sizeof(data)));
    for(size_t i=0;i<sizeof(out);i++)assert(!out[i]);
    accessory[64]^=1;
    assert(lh_bridge_probe_clear() && lh_accessory_load(out,sizeof(out))==sizeof(data));
}

static void test_power_grant(void){
    const uint8_t phone[]="synthetic profile";
    const uint8_t grant[]="synthetic scoped grant";
    uint8_t out[128],zeros[128]={0},full[129];
    memset(full,0xab,sizeof full);
    assert(lh_power_grant_load(out,sizeof out)==0 && !lh_power_grant_save(grant,sizeof grant));
    assert(lh_phone_create(phone,sizeof phone,100));
    assert(!lh_power_grant_save(NULL,1) && !lh_power_grant_save(grant,0) &&
           !lh_power_grant_save(full,sizeof full));
    assert(lh_power_grant_save(full,128));
    assert(lh_power_grant_load(out,sizeof out)==128 && !memcmp(out,full,128));
    assert(lh_power_grant_load(out,127)<0 && !memcmp(out,zeros,127));
    assert(lh_power_grant_save(grant,sizeof grant));
    assert(!contains(extra[6].data,extra[6].size,(const char*)grant));
    assert(lh_phone_advance(101));
    assert(lh_power_grant_load(out,sizeof out)==sizeof grant && !memcmp(out,grant,sizeof grant));
    fail_commit=true;
    assert(!lh_power_grant_save(full,1) && !lh_power_grant_revoke());
    fail_commit=false;
    assert(lh_power_grant_load(out,sizeof out)==sizeof grant && !memcmp(out,grant,sizeof grant));
    assert(!atomic_flag_test_and_set(&phone_busy));
    assert(lh_power_grant_load(out,sizeof out)<0 && !lh_power_grant_save(full,1) && !lh_power_grant_revoke());
    atomic_flag_clear(&phone_busy);
    for(int i=3;i<=6;i++){
        if(i==5)continue; // no revocation record yet
        extra[i].data[16]^=1;
        memset(out,1,sizeof out);
        assert(lh_power_grant_load(out,sizeof out)<0 && !memcmp(out,zeros,sizeof out));
        assert(!lh_power_grant_save(full,1));
        extra[i].data[16]^=1;
    }
    assert(lh_phone_revoke());
    assert(lh_power_grant_load(out,sizeof out)<0 && !lh_power_grant_save(full,1));
    // Simulate a later lifecycle with identical plaintext but a fresh seal.
    // The old authorized blob must not reappear under that profile.
    memset(extra+3,0,3*sizeof *extra);
    assert(lh_phone_create(phone,sizeof phone,102));
    assert(lh_power_grant_load(out,sizeof out)<0 && !lh_power_grant_save(full,1));
    assert(lh_power_grant_revoke() && lh_power_grant_revoke());
    assert(lh_power_grant_load(out,sizeof out)==0 && lh_power_grant_save(full,1));
    assert(lh_power_grant_load(out,sizeof out)==1 && out[0]==full[0]);
    extra[6].data[16]^=1;
    assert(lh_power_grant_revoke() && lh_power_grant_load(out,sizeof out)==0);
    assert(lh_phone_load(out,sizeof out)==sizeof phone && !memcmp(out,phone,sizeof phone));
    memset(extra+3,0,4*sizeof *extra); // independent phone fixture follows
    puts("Scoped power grant isolation, bounds, revocation and phone lifecycle checks passed");
}
static void test_phone(void){
    const uint8_t data[]="synthetic phone profile";
    uint8_t out[sizeof data],zeros[sizeof data]={0};
    uint64_t utc=123;
    assert(lh_phone_load(out,sizeof out)==0 && !lh_phone_floor(&utc) && !utc);
    assert(!lh_phone_revoke() && !lh_phone_advance(123));
    assert(!lh_phone_create(data,sizeof data,0) && !lh_phone_create(data,0,123));
    fail_commit=true;
    assert(!lh_phone_create(data,sizeof data,123) && !extra[3].size && !extra[4].size);
    fail_commit=false;
    fail_phone_profile=true;
    assert(!lh_phone_create(data,sizeof data,123) && !extra[3].size && extra[4].size);
    fail_phone_profile=false;
    assert(lh_phone_load(out,sizeof out)==0 && !lh_phone_floor(&utc));
    assert(!lh_phone_create(zeros,sizeof zeros,124) && !lh_phone_create(data,sizeof data,122));
    assert(lh_phone_create(data,sizeof data,124));
    assert(!contains(extra[3].data,extra[3].size,(const char*)data));
    assert(!lh_phone_create(data,sizeof data,125) && !lh_phone_create(zeros,sizeof zeros,126));
    assert(lh_phone_floor(&utc) && utc==124 && !lh_phone_advance(123));
    assert(lh_phone_load(out,sizeof out)==sizeof data && !memcmp(data,out,sizeof data));
    assert(lh_phone_load(out,sizeof out-1)<0);
    fail_commit=true;
    assert(lh_phone_advance(124) && !lh_phone_advance(125) && !lh_phone_revoke());
    fail_commit=false;
    assert(lh_phone_floor(&utc) && utc==124 && lh_phone_advance(126));
    assert(lh_phone_floor(&utc) && utc==126 && !lh_phone_advance(125));
    device_key_variant++;
    assert(lh_phone_load(out,sizeof out)<0 && !lh_phone_advance(127));
    device_key_variant--;
    extra[4].data[16]^=1;
    assert(lh_phone_load(out,sizeof out)<0 && !lh_phone_advance(127) && !lh_phone_floor(&utc));
    extra[4].data[16]^=1;
    extra[3].data[16]^=1;
    assert(lh_phone_load(out,sizeof out)<0 && !lh_phone_create(data,sizeof data,127));
    extra[3].data[16]^=1;
    test_slot_t original=extra[3];
    extra[3]=extra[0]; // lab server profile cannot substitute for the phone profile
    uint8_t large[BRIDGE_MAX];
    assert(lh_phone_load(large,sizeof large)<0);
    extra[3]=original;
    assert(lh_phone_load(out,sizeof out)==sizeof data && !memcmp(data,out,sizeof data));
    assert(lh_phone_revoke());
    assert(lh_phone_load(out,sizeof out)<0 && !memcmp(zeros,out,sizeof out));
    assert(!lh_phone_floor(&utc) && !utc && !lh_phone_advance(128));
    assert(!lh_phone_create(data,sizeof data,129));
    extra[5].data[16]^=1;
    assert(lh_phone_load(out,sizeof out)<0 && !lh_phone_create(data,sizeof data,130));
    assert(!memcmp(&extra[3],&original,sizeof original));
    puts("Phone vault isolation, interrupted create, UTC rollback, tamper and durable revocation passed");
}
static void test_homekit(void){
    uint8_t salt[16]={2},verifier[384]={3},secret[32]={4},pub[32]={5},id[6]={6};
    uint8_t out[384],controller[97]={7},aid[4]={2},next[4]={3};
    char *part=hap_platform_keystore_get_nvs_partition_name();
    char *fac=hap_platform_keystore_get_factory_nvs_partition_name();
    assert(lh_homekit_store_status()==0 && !lh_homekit_store_ok());
    fail_commit=true;
    assert(!lh_homekit_store_provision("TEST",salt,verifier) && !hap_size);
    fail_commit=false;
    assert(lh_homekit_store_provision("TEST",salt,verifier));
    assert(!lh_homekit_store_provision("NEXT",salt,verifier) && lh_homekit_store_status()==1);
    assert(!hap_platform_keystore_init_partition(part,false));
    assert(!hap_platform_keystore_init_partition(fac,true) && lh_homekit_store_ok());
    size_t n=sizeof(out);
    assert(!hap_platform_keystore_get(fac,"hap_setup","setup_verifier",out,&n));
    assert(n==sizeof(verifier) && !memcmp(out,verifier,n));
    assert(!hap_platform_keystore_get(fac,"hap_setup","setup_salt",out,&n));
    assert(n==sizeof(salt) && !memcmp(out,salt,n));
    assert(!hap_platform_keystore_get(fac,"hap_setup","setup_id",out,&n));
    assert(n==5 && !strcmp((char*)out,"TEST") && !contains(hap,hap_size,"TEST"));
    assert(hap_platform_keystore_get(part,"hap_main","acc_id",out,&n)<0);
    uint8_t before[sizeof(hap)];
    memcpy(before,hap,hap_size);
    assert(!hap_platform_keystore_set(part,"hap_main","acc_id",id,sizeof(id)));
    assert(!hap_platform_keystore_set(part,"hap_main","ltska",secret,sizeof(secret)));
    assert(!memcmp(before,hap,hap_size)); // no torn identity
    assert(!hap_platform_keystore_set(part,"hap_main","ltpka",pub,sizeof(pub)));
    assert(!hap_platform_keystore_set(part,"hap_main","cur_aid",next,sizeof(next)));
    assert(!hap_platform_keystore_set(part,"hap_main","synthetic",aid,sizeof(aid)));
    assert(!hap_platform_keystore_set(part,"hap_ctrl","15",controller,sizeof(controller)));
    initialized=false;
    assert(!hap_platform_keystore_init_partition(part,false));
    n=sizeof(out);
    assert(!hap_platform_keystore_get(part,"hap_ctrl","15",out,&n));
    assert(n==sizeof(controller) && !memcmp(out,controller,n));
    assert(!hap_platform_keystore_get(part,"hap_main","ltska",out,&n));
    assert(n==sizeof(secret) && !memcmp(out,secret,n));
    assert(!hap_platform_keystore_get(part,"hap_main","synthetic",out,&n));
    assert(n==4 && !memcmp(out,aid,n));
    assert(!hap_platform_keystore_get(part,"hap_main","cur_aid",out,&n) && !memcmp(out,next,n));
    assert(hap_platform_keystore_delete_namespace(part,"hap_ctrl")<0);
    assert(hap_platfrom_keystore_erase_partition(PART)<0);
    memcpy(before,hap,hap_size);
    fail_commit=true;
    assert(hap_platform_keystore_delete(part,"hap_ctrl","15")<0 && !lh_homekit_store_ok());
    assert(!memcmp(before,hap,hap_size));
    fail_commit=false;failed=false;
    assert(!hap_platform_keystore_delete(part,"hap_ctrl","15"));
    assert(hap_platform_keystore_get(part,"hap_ctrl","15",out,&n)<0 && lh_homekit_store_ok());
    device_key_variant++;assert(lh_homekit_store_status()<0);device_key_variant--;
    hap[16]^=1;
    assert(lh_homekit_store_status()<0 && !lh_homekit_store_provision("TEST",salt,verifier));
    assert(hap_platform_keystore_get(part,"hap_main","acc_id",out,&n)<0 && !lh_homekit_store_ok());
    assert(hap_platform_keystore_set(part,"hap_main","acc_id",id,sizeof(id))<0);
    hap[16]^=1;
    assert(lh_homekit_store_status()==1);
    puts("HomeKit vault isolation, atomic identity, stable accessory IDs, controller reload and fail-closed storage passed");
}
static void test_bridge_probe(void){
    uint8_t data[BRIDGE_MAX+1],out[BRIDGE_MAX],saved[128+32];
    assert(bridge_size==sizeof(saved));
    memcpy(saved,bridge,sizeof(saved));
    memset(data,0x52,sizeof(data));
    assert(lh_bridge_probe_clear() && lh_bridge_probe_load(out,sizeof(out))==0);
    assert(!lh_bridge_probe_save(data,0) && !lh_bridge_probe_save(data,sizeof(data)));
    fail_commit=true;assert(!lh_bridge_probe_save(data,1) && !probe_size);fail_commit=false;
    assert(lh_bridge_probe_save(data,BRIDGE_MAX));
    assert(memcmp(probe+32,data,BRIDGE_MAX) && memcmp(probe,bridge,4));
    assert(!lh_bridge_probe_save(data,1) && lh_bridge_probe_load(out,BRIDGE_MAX-1)==-1);
    assert(lh_bridge_probe_load(out,sizeof(out))==BRIDGE_MAX && !memcmp(data,out,BRIDGE_MAX));
    device_key_variant++;assert(lh_bridge_probe_load(out,sizeof(out))==-1);device_key_variant--;
    probe[55]^=1;
    assert(lh_bridge_probe_load(out,sizeof(out))==-1 && !lh_bridge_probe_save(data,2));
    for(size_t i=0;i<sizeof(out);i++)assert(!out[i]);
    fail_commit=true;assert(!lh_bridge_probe_clear() && probe_size);fail_commit=false;
    assert(lh_bridge_probe_clear() && lh_bridge_probe_load(out,sizeof(out))==0);
    assert(lh_bridge_probe_save(data,128));
    assert(!crypt_record(probe,probe+32,out,128,probe_slot.magic,bridge_slot.domain,false));
    memcpy(probe,bridge,bridge_size);
    assert(lh_bridge_probe_load(out,sizeof(out))==-1);
    assert(lh_bridge_probe_clear() && lh_bridge_probe_clear() && !probe_size);
    assert(bridge_size==sizeof(saved) && !memcmp(bridge,saved,sizeof(saved)));
    assert(lh_bridge_vault_load(out,sizeof(out))==128 && out[0]==0x6a);
    lh_gateway_credentials_t g;
    assert(lh_gateway_load(&g) && present && owned_present);
}
static void test_gateway(void){
    char digest[65];
    char *stage[]={"gateway-plan","7","192.0.2.1"};
    char *commit[]={"gateway-apply","7",digest};
    lh_gateway_credentials_t g,empty={0};
    assert(!lh_gateway_load(&g)&&gateway_read(&g)==0);
    key_protected=false;assert(gateway_plan(3,stage));key_protected=true;
    cancel_gateway=true;assert(gateway_plan(3,stage));cancel_gateway=false;
    assert(!gateway_plan(3,stage)&&plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest));
    assert(!contains(&gateway_candidate,sizeof(gateway_candidate),"synthetic_generated_key"));
    assert(!gateway_plan(3,stage)&&gateway_apply(3,commit)&&!gateway_size);
    assert(plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest));
    assert(gateway_apply(3,commit));
    assert(!gateway_plan(3,stage)&&plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest));
    revision++;assert(gateway_apply(3,commit)&&!gateway_size);revision--;
    assert(!gateway_plan(3,stage)&&plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest));
    topology_byte++;assert(gateway_apply(3,commit)&&!gateway_size);topology_byte--;
    assert(!gateway_plan(3,stage)&&plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest));
    clock_us+=PLAN_TTL_US;assert(gateway_apply(3,commit)&&!gateway_size);
    assert(!gateway_plan(3,stage)&&plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest));
    fail_commit=true;assert(gateway_apply(3,commit)&&!gateway_size);fail_commit=false;
    assert(!gateway_plan(3,stage)&&plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest));
    assert(!gateway_apply(3,commit)&&!present&&!owned_present&&gateway_size==sizeof(gateway));
    assert(!contains(&gateway,sizeof(gateway),"synthetic_generated_key")&&gateway_plan(3,stage));
    revision++;assert(lh_gateway_load(&g)&&!strcmp(g.ip,stage[2])&&!strcmp(g.identity,"synthetic_id")&&
        !strcmp(g.psk,"synthetic_generated_key"));revision--;
    gateway.ciphertext[0]^=1;
    assert(!lh_gateway_load(&g)&&!memcmp(&g,&empty,sizeof(g))&&gateway_plan(3,stage));
    gateway.ciphertext[0]^=1;
    device_key_variant++;assert(!lh_gateway_load(&g)&&!memcmp(&g,&empty,sizeof(g)));device_key_variant--;
    assert(lh_gateway_load(&g));
}
static void test_admin(void){
    uint8_t key[32],zero[32]={0};
    assert(!lh_admin_key(key));
    assert(provision_admin(1,NULL) && !admin_size);
    valid_admin=true;
    fail_commit=true;assert(provision_admin(1,NULL) && !admin_size);fail_commit=false;
    assert(!provision_admin(1,NULL) && lh_admin_key(key));
    for(unsigned i=0;i<32;i++)assert(key[i]==i);
    assert(memcmp(admin+32,key,32) && provision_admin(1,NULL));
    admin[35]^=1;assert(!lh_admin_key(key) && !memcmp(key,zero,32));admin[35]^=1;
    device_key_variant++;assert(!lh_admin_key(key));device_key_variant--;
    assert(lh_admin_key(key));
}
static void test_remote_boot(void){
    envelope_t original=persisted;
    assert(!lh_vault_prepare_remote(6,&topology_byte,1,false));
    assert(lh_vault_prepare_remote(7,&topology_byte,1,false) && !successor_size);
    fail_commit=true;assert(!lh_vault_prepare_remote(7,&topology_byte,1,true));fail_commit=false;
    assert(lh_vault_prepare_remote(7,&topology_byte,1,true) && successor_size);
    assert(!lh_remote_rebind(8) && !memcmp(&original,&persisted,sizeof(original)));
    revision=8;
    radio_busy=true;assert(!lh_remote_rebind(8));radio_busy=false;
    topology_byte++;assert(!lh_remote_rebind(8));topology_byte--;
    successor.tag[0]^=1;assert(!lh_remote_rebind(8));successor.tag[0]^=1;
    present=false;assert(!lh_remote_rebind(8));present=true;
    assert(!memcmp(&original,&persisted,sizeof(original)));
    wifi=false; // Power loss between apply and rebind. Recovery precedes radio startup.
    lh_vault_autostart();
    wifi=true;
    assert(boot_matter==1 && boot_wifi==1 && boot_zigbee==1);
    credentials_t after;
    assert(load(&after)==BOOT_IMPORTED && after.revision==8 && after.matter.target_node==8 &&
        after.matter.target_profile==1 && after.matter.target_position==1 && after.matter.key[0]==0x71);
    assert(lh_remote_rebind(8) && !radio_busy);
    persisted=original;
    assert(lh_remote_rebind(8) && !radio_busy);
    persisted=original;revision=7;successor_size=0;
    boot_matter=boot_wifi=boot_zigbee=0;
}
int main(void){
    char *plan7[]={"boot-plan","7","10","1234"};
    char *apply7[]={"boot-apply","7",reviewed};
    char *rebind8[]={"boot-rebind-plan","8"};
    char *apply8[]={"boot-apply","8",reviewed};
    char *off[]={"boot-disable"};
    lh_vault_register_console();
    assert(lh_claim_unused());
    fail_commit=true;
    lh_pending_t example={.id={1},.size=1,.leaf={1}};
    uint8_t record[sizeof example],restored[sizeof example];
    memcpy(record,&example,sizeof example);
    assert(!lh_claim_stage(record,sizeof record));
    assert(!lh_claim_load(restored,sizeof restored));
    fail_commit=false;
    assert(lh_claim_stage(record,sizeof record));
    assert(!lh_claim_stage(record,sizeof record));
    assert(lh_claim_load(restored,sizeof restored)==sizeof record);
    assert(!memcmp(record,restored,sizeof record));
    enroll[36]^=1;
    assert(lh_claim_load(restored,sizeof restored)<0);
    enroll[36]^=1;
    fail_commit=true;
    assert(!lh_claim_mark_used() && !lh_claim_committed());
    fail_commit=false;
    assert(lh_claim_unused() && lh_claim_mark_used());
    assert(!lh_claim_unused() && !lh_claim_mark_used());
    claim[0]^=1;
    assert(!lh_claim_unused() && !lh_claim_mark_used());
    claim[0]^=1;
    assert(lh_claim_committed());
    uint64_t floor=0;
    assert(lh_owner_create(record,sizeof record,123));
    assert(!lh_owner_create(record,sizeof record,124));
    assert(lh_owner_load(restored,sizeof restored)==sizeof record && !memcmp(record,restored,sizeof record));
    assert(lh_owner_floor(&floor) && floor==123 && !lh_owner_advance(122));
    fail_commit=true;
    assert(!lh_owner_advance(124) && !lh_owner_revoke());
    fail_commit=false;
    assert(lh_owner_floor(&floor) && floor==123 && lh_owner_advance(124));
    extra[0].data[0]^=1;
    assert(lh_owner_load(restored,sizeof restored)<0);
    extra[0].data[0]^=1;
    test_power_grant();
    test_phone();
    assert(lh_owner_floor(&floor) && floor==124 && lh_claim_committed());
    assert(lh_owner_load(restored,sizeof restored)==sizeof record && !memcmp(record,restored,sizeof record));
    assert(lh_owner_revoke() && !lh_claim_committed());
    assert(lh_owner_load(restored,sizeof restored)<0 && !lh_claim_unused());
    extra[2].data[0]^=1;
    assert(!lh_claim_committed());
    memset(extra,0,sizeof extra);
    enroll_size=0;
    claim_size=0; // independent legacy fixture with no tombstone
    test_admin();
    assert(!lh_claim_unused() && !lh_claim_mark_used() && !claim_size);
    test_bridge_store();
    test_gateway();
    lh_vault_autostart();assert(!boot_wifi&&boot_lab_wifi==1);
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
    char *behavior[]={"boot-behavior-plan","7","auto","resume"};
    credentials_t inspected={0};
    assert(!review(behavior_plan,4,behavior));
    assert(load(&inspected)==BOOT_IMPORTED && !inspected.matter.target_profile);
    topology_byte='y';assert(apply(3,apply7));assert(review(behavior_plan,4,behavior));topology_byte='x';
    assert(!review(behavior_plan,4,behavior) && !apply(3,apply7));
    assert(load(&inspected)==BOOT_IMPORTED && inspected.matter.target_profile==1 &&
        inspected.matter.target_position==1 && inspected.matter.key[0]==0x71);
    test_remote_boot();
    char *watch[]={"boot-watch","7","30"};
    envelope_t before_watch=persisted;
    assert(!boot_start(3,watch)&&boot_matter==1&&boot_zigbee==1);
    assert(!memcmp(&persisted,&before_watch,sizeof(persisted)));
    watch[2]="10";assert(boot_start(3,watch));watch[2]="0";assert(boot_start(3,watch));
    watch[2]="30";assert(boot_start(2,watch));watch[1]="8";assert(boot_start(3,watch));watch[1]="7";
    assert(boot_matter==1&&boot_zigbee==1);
    boot_matter=boot_zigbee=0;
    char *persist_watch[]={"boot-watch-plan","7","30"};
    persist_watch[2]="10";assert(review(watch_plan,3,persist_watch)&&!candidate);
    persist_watch[2]="0";assert(review(watch_plan,3,persist_watch)&&!candidate);
    persist_watch[2]="30";persist_watch[1]="8";assert(review(watch_plan,3,persist_watch)&&!candidate);
    persist_watch[1]="7";radio_busy=true;assert(review(watch_plan,3,persist_watch)&&!candidate);radio_busy=false;
    assert(!review(watch_plan,3,persist_watch));
    topology_byte='y';assert(apply(3,apply7));topology_byte='x';
    assert(!memcmp(&persisted,&before_watch,sizeof(persisted)));
    assert(!review(watch_plan,3,persist_watch)&&!apply(3,apply7));
    assert(load(&inspected)==BOOT_IMPORTED && inspected.matter.target_position==3 &&
        inspected.matter.peer_node==30 && inspected.matter.target_profile==1);
    lh_vault_autostart();assert(boot_matter==1&&boot_wifi==1&&boot_zigbee==1);
    boot_matter=boot_wifi=boot_zigbee=0;
    assert(review(behavior_plan,4,behavior)&&!candidate);
    persist_watch[2]="off";assert(!review(watch_plan,3,persist_watch)&&!apply(3,apply7));
    assert(load(&inspected)==BOOT_IMPORTED && inspected.matter.target_position==1 &&
        !inspected.matter.peer_node && inspected.matter.target_profile==1);
    behavior[2]="default";behavior[3]="topology";
    assert(!review(behavior_plan,4,behavior) && !apply(3,apply7));
    assert(load(&inspected)==BOOT_IMPORTED && !inspected.matter.target_profile &&
        !inspected.matter.target_position);
    assert(boot_start(3,watch)==1&&!boot_matter);
    lh_wipe(&inspected,sizeof(inspected));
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
    char *issuer_check_args[]={"fabric-check"};
    assert(!fabric_check(1,issuer_check_args)&&!owned_present&&!memcmp(&saved,&persisted,sizeof(saved)));
    radio_busy=true;assert(fabric_check(1,issuer_check_args)==1);radio_busy=false;
    wifi=false;assert(fabric_check(1,issuer_check_args)==1);wifi=true;
    key_protected=false;assert(fabric_check(1,issuer_check_args)==1);key_protected=true;
    valid_identity=false;assert(fabric_check(1,issuer_check_args)==1&&!owned_present);valid_identity=true;
    char *create[]={"fabric-create","1234"};
    owned_t owned={0};
    wifi=false;assert(fabric_create(2,create)==1&&!owned_present);wifi=true;
    key_protected=false;assert(fabric_create(2,create)==1&&!owned_present);key_protected=true;
    fail_commit=true;assert(fabric_create(2,create)==1&&!owned_present);fail_commit=false;
    assert(!fabric_create(2,create)&&owned_present&&owned_load(&owned)==1&&owned.matter.local_node==20&&owned.issuer[0]==0x44);
    owned_envelope_t owned_saved=owned_persisted;
    assert(!fabric_check(1,issuer_check_args)&&!memcmp(&owned_saved,&owned_persisted,sizeof(owned_saved)));
    valid_identity=false;assert(fabric_check(1,issuer_check_args)==1);valid_identity=true;
    assert(fabric_create(2,create)==1&&!memcmp(&owned_saved,&owned_persisted,sizeof(owned_saved)));
    assert(!memcmp(&saved,&persisted,sizeof(saved)));
    char *owned7[]={"boot-plan-owned","7"};
    topology_node=20;assert(review(plan_owned,2,owned7)==1&&!candidate&&!memcmp(&saved,&persisted,sizeof(saved)));topology_node=10;
    owned_persisted.header[16]^=1;assert(owned_load(&owned)==-1&&owned.issuer[0]==0);
    assert(fabric_check(1,issuer_check_args)==1);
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
    unsigned lab_before_full_boot=boot_lab_wifi;
    wifi=false;lh_vault_autostart();assert(boot_wifi==1&&boot_matter==1&&boot_zigbee==1);
    assert(boot_lab_wifi==lab_before_full_boot);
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
    persist_watch[1]="8";persist_watch[2]="30";assert(review(watch_plan,3,persist_watch)&&!candidate);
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
    test_bridge_probe();
    test_accessory();
    test_homekit();
    assert(!memcmp(&owned_persisted,&original_issuer,sizeof(original_issuer)));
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
    puts("Vault host: isolated create-only bridge probe, real AES-GCM envelope, wrong tag/key, expiry, failed commit, stale revision, rebind, offline boot and bounded startup retry, issuer upgrade, durable peer reservations, authenticated boot origin, exact plan ID, authenticated topology hash and legacy reauthorization passed");
}
