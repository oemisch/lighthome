// Exercise actual firmware vault state machine and record encoding against
// simulated eFuses/NVS/radios and independently implemented real AES-GCM.
#include <assert.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include "../main/vault.c"
static bool key_protected=true, second_key=false, wifi=true, radio_busy=false, valid_identity=true;
static bool fail_commit=false;
static uint64_t revision=7;
static int64_t clock_us=100;
static unsigned boot_wifi,boot_matter,boot_zigbee,nonce_counter;
static uint8_t device_key_variant;
static envelope_t persisted, pending;
static bool present, pending_present;
static const char ssid[]="SYNTHETIC_WIFI";
static const char password[]="SYNTHETIC_PASSPHRASE";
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
bool esp_flash_encryption_enabled(void){return false;}
bool esp_secure_boot_enabled(void){return false;}
void lh_wipe(void *p,size_t n){OPENSSL_cleanse(p,n);}
bool lh_wifi_ready(void){return wifi;}
bool lh_matter_route_busy(void){return radio_busy;}
bool lh_wifi_capture(lh_wifi_credentials_t *c){
    assert(wifi);strcpy(c->ssid,ssid);strcpy(c->password,password);c->band=1;return true;
}
bool lh_matter_prompt_identity(lh_matter_request_t *r){
    memset(r->key,0x71,sizeof(r->key));memset(r->ipk,0x82,sizeof(r->ipk));
    r->root_len=1;r->noc_len=1;r->root[0]=1;r->noc[0]=2;return true;
}
bool lh_matter_validate_identity(const lh_matter_request_t *r){return valid_identity&&r->local_node==10;}
bool lh_wifi_start_saved(const lh_wifi_credentials_t *c){
    assert(!strcmp(c->ssid,ssid)&&!strcmp(c->password,password));boot_wifi++;return true;
}
bool lh_matter_start_saved(const lh_matter_request_t *r){
    assert(r->action==9&&r->target_node==revision&&r->local_node==10&&r->key[0]==0x71);boot_matter++;return true;
}
esp_err_t lh_zigbee_resume(void){boot_zigbee++;return ESP_OK;}
int lh_config_load(uint8_t *out,size_t cap,uint64_t *rev){assert(cap>=1);out[0]='x';*rev=revision;return 1;}
bool lh_config_boot_valid(const uint8_t *data,size_t len,uint64_t local,bool *zb){
    assert(len==1&&data[0]=='x');*zb=true;return local==10;
}
esp_err_t nvs_flash_init_partition(const char *p){assert(!strcmp(p,PART));return ESP_OK;}
esp_err_t nvs_open_from_partition(const char *p,const char *n,int mode,nvs_handle_t *h){
    assert(!strcmp(p,PART)&&!strcmp(n,NS));*h=mode;
    pending=persisted;pending_present=present;return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char *k,void *out,size_t *size){
    assert(h==NVS_READONLY&&!strcmp(k,KEY));if(!present)return ESP_ERR_NVS_NOT_FOUND;
    assert(*size>=sizeof(persisted));*size=sizeof(persisted);memcpy(out,&persisted,*size);return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *k,const void *in,size_t size){
    assert(h==NVS_READWRITE&&!strcmp(k,KEY)&&size==sizeof(pending));
    memcpy(&pending,in,size);pending_present=true;return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h,const char *k){assert(h==NVS_READWRITE&&!strcmp(k,KEY));pending_present=false;return ESP_OK;}
esp_err_t nvs_commit(nvs_handle_t h){assert(h==NVS_READWRITE);if(fail_commit)return ESP_FAIL;persisted=pending;present=pending_present;return ESP_OK;}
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
int main(void){
    char *plan7[]={"boot-plan","7","10","1234"};
    char *apply7[]={"boot-apply","7"};
    char *rebind8[]={"boot-rebind-plan","8"};
    char *apply8[]={"boot-apply","8"};
    char *off[]={"boot-disable"};
    lh_vault_register_console();
    lh_vault_autostart();assert(!boot_wifi);
    char *test[]={"vault-self-test"};assert(!self_test(1,test)&&!present);
    key_protected=false;assert(plan(4,plan7)==1);key_protected=true;
    second_key=true;assert(plan(4,plan7)==1);second_key=false;
    valid_identity=false;assert(plan(4,plan7)==1&&!candidate);valid_identity=true;
    assert(!plan(4,plan7)&&candidate&&!contains(candidate,sizeof(*candidate),password)&&!present);
    clock_us+=PLAN_TTL_US+1;assert(apply(2,apply7)==1&&!present&&!candidate);
    assert(!plan(4,plan7));fail_commit=true;assert(apply(2,apply7)==1&&!present);fail_commit=false;
    assert(!plan(4,plan7));assert(!apply(2,apply7)&&present);
    assert(!contains(&persisted,sizeof(persisted),ssid)&&!contains(&persisted,sizeof(persisted),password));
    envelope_t saved=persisted;
    // Unauthenticated data, lost key and changed topology must never start radios.
    persisted.tag[0]^=1;lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    persisted.ciphertext[0]^=1;lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    persisted.nonce[0]^=1;lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    persisted.magic[3]='2';lh_vault_autostart();assert(!boot_wifi);persisted=saved;
    device_key_variant=1;lh_vault_autostart();assert(!boot_wifi);device_key_variant=0;
    key_protected=false;lh_vault_autostart();assert(!boot_wifi);key_protected=true;
    assert(!plan(4,plan7));revision=8;assert(apply(2,apply7)==1&&present&&!memcmp(&saved,&persisted,sizeof(saved)));
    lh_vault_autostart();assert(!boot_wifi);
    assert(!rebind(2,rebind8)&&!apply(2,apply8)&&memcmp(saved.nonce,persisted.nonce,sizeof(saved.nonce)));
    // AP not yet ready at boot: driver and reconnecting controller still start.
    wifi=false;lh_vault_autostart();assert(boot_wifi==1&&boot_matter==1&&boot_zigbee==1);
    assert(!disable(1,off)&&!present);lh_vault_autostart();assert(boot_wifi==1);
    puts("Vault host: real AES-GCM envelope, wrong tag/key, expiry, failed commit, stale revision, rebind, offline boot and disable passed");
}
