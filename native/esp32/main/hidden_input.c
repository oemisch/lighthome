// Console-only adapter: bypass linenoise/history, suppress board echo, and
// restore the console's original input mode after a bounded hidden prompt.
#include "wifi.h"
#include "hidden_input.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static int read_byte(void *context,uint8_t *byte){
    int fd=*(const int *)context;
    ssize_t n=read(fd,byte,1);
    if(n==1)return 1;
    if(n==0||errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR)return 0;
    return -1;
}
static uint64_t now_ms(void *context){(void)context;return (uint64_t)esp_timer_get_time()/1000u;}
static void wait_for_input(void *context){(void)context;vTaskDelay(1);}

bool lh_hidden_input(const char *prompt,char *out,size_t capacity){
    if(!out||!capacity)return false;
    lh_wipe(out,capacity);
    int fd=fileno(stdin);
    int flags=fcntl(fd,F_GETFL);
    if(flags<0||fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0){
        puts("Hidden entry unavailable; no input accepted.");return false;
    }
    // Keep this exact prompt suffix for the existing lab/topology helpers.
    printf("%s (hidden; Ctrl-C cancels): ",prompt);fflush(stdout);
    const lh_hidden_reader_t reader={.context=&fd,.read_byte=read_byte,.now_ms=now_ms,.wait=wait_for_input};
    lh_hidden_result_t result=lh_hidden_read(&reader,out,capacity,120000,300000,100,2000);
    if(result==LH_HIDDEN_BUSY){
        // The rejected buffer has already been wiped. An ongoing paste
        // must never become ordinary REPL text/history. Stop accepting
        // secrets and keep discarding until the USB input becomes quiet;
        // disconnecting the terminal also lets this exit.
        puts("\nHidden input rejected; stop sending data while the console discards queued input.");
        while(lh_hidden_discard(&reader,100,2000)==LH_HIDDEN_BUSY){}
    }
    if(fcntl(fd,F_SETFL,flags)<0)result=LH_HIDDEN_IO;
    puts("");
    if(result!=LH_HIDDEN_OK){
        lh_wipe(out,capacity);
        puts("Hidden entry ended without acceptance. Restart the command; never paste credentials at the normal prompt.");
        return false;
    }
    return true;
}
