#include "phone_time.h"
#include <string.h>

#define MIN_UTC UINT64_C(1704067200) // Mon 2024-01-01
#define MAX_UTC UINT64_C(4102444800) // Fri 2100-01-01

static int decimal(const char *s, int n) {
    int value=0;
    for(int i=0;i<n;++i){
        if(s[i]<'0'||s[i]>'9')return -1;
        value=value*10+s[i]-'0';
    }
    return value;
}
static bool leap(int y){return y%4==0 && (y%100!=0 || y%400==0);}

// Strict IMF-fixdate. No local timezone, locale, or normalization of invalid dates.
static bool parse_date(const char *s,uint64_t *utc){
    static const char *const months[]={"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    static const int lengths[]={31,28,31,30,31,30,31,31,30,31,30,31};
    static const char *const days[]={"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    if(!s || strlen(s)!=29 || memcmp(s+3,", ",2) || s[7]!=' ' || s[11]!=' ' ||
       s[16]!=' ' || s[19]!=':' || s[22]!=':' || memcmp(s+25," GMT",4))return false;
    int day=decimal(s+5,2),year=decimal(s+12,4),month=0;
    int h=decimal(s+17,2),m=decimal(s+20,2),sec=decimal(s+23,2);
    while(month<12 && memcmp(months[month],s+8,3))++month;
    if(year<2024||year>2100||month==12||day<1||day>lengths[month]+(month==1&&leap(year))||
       h<0||h>23||m<0||m>59||sec<0||sec>59)return false;
    int elapsed=day-1;
    for(int i=2024;i<year;++i)elapsed+=365+leap(i);
    for(int i=0;i<month;++i)elapsed+=lengths[i]+(i==1&&leap(year));
    if(memcmp(s,days[(elapsed+1)%7],3))return false;
    uint64_t timestamp=MIN_UTC+(uint64_t)elapsed*86400+h*3600+m*60+sec;
    if(timestamp>MAX_UTC)return false;
    *utc=timestamp;
    return true;
}

static bool agree(uint64_t a,uint64_t b,uint64_t floor){
    return a>=floor && b>=floor && (a>b?a-b:b-a)<=10;
}

#ifdef LH_PHONE_TIME_TEST
#include <assert.h>
int main(void){
    uint64_t utc=0;
    assert(parse_date("Mon, 01 Jan 2024 00:00:00 GMT",&utc)&&utc==MIN_UTC);
    assert(parse_date("Thu, 29 Feb 2024 12:34:56 GMT",&utc)&&utc==1709210096);
    assert(parse_date("Fri, 01 Jan 2100 00:00:00 GMT",&utc)&&utc==MAX_UTC);
    assert(!parse_date("Mon, 01 Jan 2024 00:00:00 UTC",&utc));
    assert(!parse_date("Mon, 01 Jan 2024 00:00:00 GMT ",&utc));
    assert(!parse_date("Tue, 01 Jan 2024 00:00:00 GMT",&utc));
    assert(!parse_date("Sat, 29 Feb 2025 00:00:00 GMT",&utc));
    assert(!parse_date("Fri, 01 Jan 2100 00:00:01 GMT",&utc));
    assert(!parse_date("Mon, 01 Jan 2024 24:00:00 GMT",&utc));
    assert(!parse_date("Mon, 01 Jan 2024 00:00:6x GMT",&utc));
    assert(!parse_date(NULL,&utc)&&utc==MAX_UTC);
    assert(agree(MIN_UTC,MIN_UTC+10,MIN_UTC));
    assert(!agree(MIN_UTC+11,MIN_UTC,MIN_UTC));
    assert(!agree(MIN_UTC-1,MIN_UTC+1,MIN_UTC));
    return 0;
}
#else
#include <stdatomic.h>
#include <stdio.h>
#include <strings.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

#if !CONFIG_MBEDTLS_HAVE_TIME_DATE || !CONFIG_MBEDTLS_CERTIFICATE_BUNDLE || !CONFIG_ESP_HTTP_CLIENT_ENABLE_HTTPS
#error "Phone time requires verified HTTPS with certificate validity checks"
#endif

typedef struct {uint64_t date;int64_t deadline;bool failed;} response_t;

static esp_err_t receive_header(esp_http_client_event_t *event){
    response_t *r=event->user_data;
    if(esp_timer_get_time()>=r->deadline || event->event_id==HTTP_EVENT_REDIRECT ||
       event->event_id==HTTP_EVENT_ERROR)r->failed=true;
    if(event->event_id==HTTP_EVENT_ON_HEADER){
        if(!event->header_key || !event->header_value)r->failed=true;
        else if(!strcasecmp(event->header_key,"Date")){
            if(r->date || !parse_date(event->header_value,&r->date))r->failed=true;
        }else if(!strcasecmp(event->header_key,"Age") && strcmp(event->header_value,"0")){
            r->failed=true;
        }
    }
    return r->failed?ESP_FAIL:ESP_OK;
}

static uint64_t request_date(const char *host,int64_t deadline){
    char url[96];
    int n=snprintf(url,sizeof(url),"%s?lh=%08lx",host,(unsigned long)esp_random());
    if(n<=0||n>=(int)sizeof(url))return 0;
    response_t response={.deadline=deadline};
    esp_http_client_config_t config={
        .url=url,.method=HTTP_METHOD_HEAD,.timeout_ms=5000,
        .disable_auto_redirect=true,.max_authorization_retries=-1,
        .transport_type=HTTP_TRANSPORT_OVER_SSL,.crt_bundle_attach=esp_crt_bundle_attach,
        .event_handler=receive_header,.user_data=&response,
    };
    esp_http_client_handle_t client=esp_http_client_init(&config);
    if(!client)return 0;
    bool ok=esp_http_client_set_header(client,"Cache-Control","no-cache, no-store, max-age=0")==ESP_OK &&
            esp_http_client_set_header(client,"Pragma","no-cache")==ESP_OK &&
            esp_http_client_perform(client)==ESP_OK;
    int status=esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return ok && status>=200 && status<300 && !response.failed &&
           esp_timer_get_time()<deadline ? response.date:0;
}

// DNS can exceed socket timeouts. Detached workers have no caller pointers,
// cannot publish late results and block further starts until fully finished.
enum { JOB_IDLE,JOB_STARTING,JOB_RUNNING,JOB_DONE,JOB_DETACHED };
static atomic_int state;
static int64_t until;
static uint64_t minimum,result;

static void collect(void *unused){
    (void)unused;
    static const char *const urls[]={
        "https://www.google.com/generate_204","https://www.apple.com/","https://www.cloudflare.com/"
    };
    uint64_t dates[3]={0};
    result=0;
    for(unsigned i=0;i<3 && !result;++i){
        int64_t now=esp_timer_get_time();
        if(state!=JOB_RUNNING || now>=until)break;
        int64_t deadline=now+5000000;
        dates[i]=request_date(urls[i],deadline<until?deadline:until);
        for(unsigned j=0;j<i;++j){
            if(agree(dates[i],dates[j],minimum)){
                result=dates[i]>dates[j]?dates[i]:dates[j];
                break;
            }
        }
    }
    int expected=JOB_RUNNING;
    if(!atomic_compare_exchange_strong(&state,&expected,JOB_DONE))state=JOB_IDLE;
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && CONFIG_SPIRAM
    vTaskDeleteWithCaps(NULL);
#else
    vTaskDelete(NULL);
#endif
}

bool lh_phone_time(uint64_t floor,uint64_t *utc){
    int expected=JOB_IDLE;
    if(!utc || floor<MIN_UTC || floor>MAX_UTC ||
       !atomic_compare_exchange_strong(&state,&expected,JOB_STARTING))return false;
    minimum=floor;
    until=esp_timer_get_time()+15000000;
    state=JOB_RUNNING;
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && CONFIG_SPIRAM
    BaseType_t created=xTaskCreateWithCaps(collect,"phone-time",16384,NULL,2,NULL,
                                          MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
#else
    BaseType_t created=xTaskCreate(collect,"phone-time",16384,NULL,2,NULL);
#endif
    if(created!=pdPASS){state=JOB_IDLE;return false;}
    while(state==JOB_RUNNING && esp_timer_get_time()<until)vTaskDelay(1);
    expected=JOB_RUNNING;
    if(atomic_compare_exchange_strong(&state,&expected,JOB_DETACHED))return false;
    bool ok=expected==JOB_DONE && result>=floor && esp_timer_get_time()<until;
    if(ok)*utc=result;
    state=JOB_IDLE;
    return ok;
}
#endif
