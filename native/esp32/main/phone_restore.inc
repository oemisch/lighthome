// Runs on a short-lived internal stack for NVS. HTTPS time retrieval and
// the read-only server use independent external stacks. Only the USB console
// can create a profile. No remote method can provision or replace it.
// v1 wire format: three big-endian length-prefixed DER fields. No
// struct padding or empty 1.5 KiB buffers consume vault pages.
#define PHONE_MAX (1+3*(2+DER_LIMIT))
static int read_profile(mobile_credentials_t *profile)
{
    uint8_t *wire=malloc(PHONE_MAX);
    if (!wire) return -1;
    int n=lh_phone_load(wire,PHONE_MAX);
    int result=n==0 ? 0 : -1;
    mobile_der_t *items[]={&profile->server_cert,&profile->server_key,&profile->admin_ca};
    if (n>0 && wire[0]==1) {
        size_t pos=1;
        for (int i=0;i<3;i++) {
            if (pos+2>(size_t)n) goto done;
            size_t len=((size_t)wire[pos]<<8)|wire[pos+1];
            pos+=2;
            if (!len || len>DER_LIMIT || pos+len>(size_t)n) goto done;
            items[i]->size=len;
            memcpy(items[i]->bytes,wire+pos,len);
            pos+=len;
        }
        if (pos==(size_t)n) result=1;
    }
done:
    lh_wipe(wire,PHONE_MAX);
    free(wire);
    return result;
}

static bool remember_profile(const mobile_credentials_t *profile)
{
    mobile_credentials_t *saved=calloc(1,sizeof *saved);
    if (!saved) return false;
    int n=read_profile(saved);
    if (!n) {
        uint8_t *wire=malloc(PHONE_MAX);
        if (wire) {
            const mobile_der_t *items[]={&profile->server_cert,&profile->server_key,&profile->admin_ca};
            size_t len=1;
            wire[0]=1;
            for (int i=0;i<3;i++) {
                wire[len++]=items[i]->size>>8;
                wire[len++]=items[i]->size&255;
                memcpy(wire+len,items[i]->bytes,items[i]->size);
                len+=items[i]->size;
            }
            if (lh_phone_create(wire,len,(uint64_t)time(NULL))) n=read_profile(saved);
            lh_wipe(wire,PHONE_MAX);
            free(wire);
        }
    }
    bool ok=n==1 && !memcmp(saved,profile,sizeof *saved);
    lh_wipe(saved,sizeof *saved);
    free(saved);
    return ok;
}

static esp_timer_handle_t restore_timer;
static atomic_flag changing=ATOMIC_FLAG_INIT;
static bool paused, persisted;
static unsigned time_failures;
static bool synced;

static void schedule_read(unsigned seconds)
{
    if (!restore_timer) return;
    (void)esp_timer_stop(restore_timer);
    if (seconds) (void)esp_timer_start_once(restore_timer, (uint64_t)seconds*1000000);
}

static bool restore_access(mobile_credentials_t *profile)
{
    uint64_t floor,utc;
    if (!lh_phone_floor(&floor) || floor<1704067200ULL || floor>4102444800ULL ||
        !lh_wifi_ready()) return false;
    // The sealed floor is only a provisional date for verifying public TLS.
    // It never opens a listener or authorizes commissioning by itself.
    if (time(NULL)<(time_t)floor) {
        struct timeval tv={.tv_sec=(time_t)floor};
        if (settimeofday(&tv,NULL)) return false;
    }
    if (!lh_phone_time(floor,&utc) || utc<floor || utc>4102444800ULL ||
        (synced && (time_t)utc+30<time(NULL))) {
        time_failures++;
        return false;
    }
    struct timeval tv={.tv_sec=(time_t)utc};
    if (settimeofday(&tv,NULL) || !valid_credentials(profile)) return false;
    if ((!synced || utc-floor>=21600) && !lh_phone_advance(utc)) return false;
    set_phone_epoch((time_t)utc,true);
    synced=true;
    time_failures=0;
    if (mobile_server) return mobile_port==PHONE_PORT && accepting_requests;
    if (!load_snapshot() || start_server(profile,true,true)!=ESP_OK) {
        if (!mobile_server) clear_snapshot();
        return false;
    }
    return true;
}

static void restore_worker(void *arg)
{
    (void)arg;
    unsigned retry=20;
    if (!atomic_flag_test_and_set(&changing)) {
        if (paused || (mobile_server && !persisted)) {
            retry=0;
        } else if (lh_wifi_ready() && lh_matter_route_busy() && !lh_admin_pending()) {
            mobile_credentials_t *profile=calloc(1,sizeof *profile);
            if (profile) {
                int n=read_profile(profile);
                if (n==0) retry=0;
                else if (n==1) {
                    persisted=true;
                    if (restore_access(profile)) retry=6*3600;
                    else if (time_failures>4) retry=300;
                } else retry=300;
                lh_wipe(profile,sizeof *profile);
                free(profile);
            }
        }
        schedule_read(retry);
        atomic_flag_clear(&changing);
    } else schedule_read(retry);
    vTaskDelete(NULL);
}

static void restore_due(void *arg)
{
    (void)arg;
    if (xTaskCreate(restore_worker,"phone-load",8192,NULL,1,NULL)!=pdPASS)
        schedule_read(20);
}

static void init_restore(void)
{
#if defined(LIGHTHOME_HAP) && !defined(LIGHTHOME_HUB_BOOT_LAB)
    esp_timer_create_args_t opts={.callback=restore_due,.name="phone-boot"};
    if (esp_timer_create(&opts,&restore_timer)==ESP_OK) schedule_read(30);
#else
    (void)restore_due;
#endif
}
