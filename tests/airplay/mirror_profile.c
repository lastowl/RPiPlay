#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mirror_test.h"
#include "audio_profile.h"

static const char *model;
int webos_bus_call(const char *uri, const char *payload, char *out, int capacity, int timeout) {
    assert(strstr(uri,"systemproperty/getSystemInfo") && strstr(payload,"modelName") && timeout>0);
    if (!model) return 0;
    snprintf(out,capacity,"{ \"returnValue\": true, \"modelName\": \"%s\" }",model);
    return 1;
}

static void check(const char *tv, int ap2, const char *choice, enum mirror_probe want) {
    model=tv;
    if (choice) setenv("RPIPLAY_MIRROR_QUALITY",choice,1);
    else unsetenv("RPIPLAY_MIRROR_QUALITY");
    mirror_profile_init(ap2);
    assert(!strcmp(mirror_profile_tv_model(),tv ? tv : ""));
    assert(mirror_profile()==want);
    assert(webos_audio_prefers_omx()==(tv && strstr(tv,"UF850")!=NULL));
    int adaptive = choice && !strcmp(choice,"adaptive");
    assert(mirror_hevc_enabled()==(want==MIRROR_QHD60 || want==MIRROR_HEVC60));
    assert(mirror_test_profile()==MIRROR_NORMAL);
    int rate = ap2 && choice ? (!strcmp(choice,"wide59") ? 59 :
                !strcmp(choice,"hevc51") ? 51 : !strcmp(choice,"full42") ? 42 : 0) : 0;
    int hevc30 = ap2 && choice && !strcmp(choice,"hevc30");
    if ((adaptive && want==MIRROR_HEVC60) || (hevc30 && tv && !strcmp(tv,"49UF850V-ZB"))) rate=MIRROR_TIMING_ADAPTIVE;
    assert(mirror_profile_fps()==(hevc30 ? 30 : 60));
    assert(mirror_profile_timing()==rate);
    assert(mirror_profile_width()==(rate==42 ? 3840 : rate==59 ? 3200 :
            ap2 && choice && !strcmp(choice,"fit60") ? 3168 : 0));
    int eligible = want==MIRROR_QHD60 && (!choice || !strcmp(choice,"auto") || adaptive);
    assert(mirror_profile_fallback()==eligible);
    assert(mirror_profile()==(eligible ? MIRROR_HD60 : want));
    assert(!mirror_profile_fallback());
    if (eligible) assert(!mirror_hevc_enabled());
}

int main(void) {
    const char *lg="49UF850V-ZB";
    assert(mirror_playback_error("umsmediainfo { \"info\": { \"errorCode\": 100, \"errorText\": \"Playing error\" }, \"type\": \"error\" }"));
    assert(!mirror_playback_error("umsmediainfo {\"type\":\"error\",\"info\":{\"errorCode\":1000,\"errorText\":\"Playing error\"}}"));
    assert(!mirror_playback_error("umsmediainfo {\"type\":\"error\",\"info\":{\"errorCode\":100,\"errorText\":\"Other\"}}"));
    assert(!mirror_playback_error("error 3"));
    assert(!mirror_playback_error("waiting"));
    check(lg,1,NULL,MIRROR_QHD60);
    check(lg,1,"qhd60",MIRROR_QHD60);
    check("49UF850V",1,"auto",MIRROR_QHD60);
    check("49UF850V-ZB2",1,"auto",MIRROR_HD60);
    /* The audio profile covers the family. Mirroring does not. */
    check("55UF850V",1,"auto",MIRROR_HD60);
    check("55TEST000",1,"auto",MIRROR_HD60);
    check(NULL,1,"auto",MIRROR_HD60);
    check(lg,0,"auto",MIRROR_HD60);
    check(lg,0,"hevc60",MIRROR_HD60);
    check(lg,1,"hd60",MIRROR_HD60);
    check(NULL,1,"qhd60",MIRROR_QHD60);
    check(lg,1,"uhd30",MIRROR_UHD30);
    check(lg,1,"hevc60",MIRROR_HEVC60);
    check(lg,1,"hevc30",MIRROR_HEVC60);
    check(NULL,1,"hevc30",MIRROR_HEVC60);
    check(lg,0,"hevc30",MIRROR_HD60);
    check(lg,1,"adaptive",MIRROR_HEVC60);
    check(lg,0,"adaptive",MIRROR_HD60);
    check("49UF850V",1,"adaptive",MIRROR_QHD60);
    check("49UF850V-ZB2",1,"adaptive",MIRROR_HD60);
    check(NULL,1,"adaptive",MIRROR_HD60);
    check(lg,1,"fit60",MIRROR_HEVC60);
    check(lg,0,"fit60",MIRROR_HD60);
    const char *profiles[] = {"wide59","hevc51","full42"};
    for (int i=0; i<3; i++) {
        check(lg,1,profiles[i],MIRROR_HEVC60);
        check(lg,0,profiles[i],MIRROR_HD60);
    }
    check(lg,1,"auto",MIRROR_QHD60);
    check(lg,1,"other",MIRROR_HD60);
    /* The file wins over the environment, and may change while running. */
    char path[] = "/tmp/mirror-quality-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    setenv("RPIPLAY_MIRROR_QUALITY_FILE",path,1);
    setenv("RPIPLAY_MIRROR_QUALITY","hd60",1);
    model=lg;
#define WRITE(text) assert(!ftruncate(fd,0) && pwrite(fd,text,sizeof(text)-1,0)==(ssize_t)sizeof(text)-1)
    WRITE("fit60\n");
    mirror_profile_init(1);
    assert(mirror_profile()==MIRROR_HEVC60 && mirror_profile_width()==3168);
    WRITE("adaptive\n");
    mirror_profile_refresh();
    assert(mirror_profile_timing()==MIRROR_TIMING_ADAPTIVE && !mirror_profile_width());
    WRITE("auto\n");
    mirror_profile_refresh();
    assert(mirror_profile()==MIRROR_QHD60 && !mirror_profile_timing());
    assert(mirror_profile_fallback());
    mirror_profile_refresh();
    assert(mirror_profile()==MIRROR_HD60);          /* the fallback stays */
    WRITE("uhd30\n");
    mirror_profile_refresh();
    assert(mirror_profile()==MIRROR_UHD30);
    WRITE("nonsense1\n");
    mirror_profile_refresh();
    WRITE("");
    mirror_profile_refresh();
    assert(!fchmod(fd,0622));
    WRITE("qhd60\n");
    mirror_profile_refresh();
    assert(mirror_profile()==MIRROR_UHD30);         /* unsafe or unknown */
    close(fd);
    unlink(path);
    mirror_profile_init(1);
    assert(mirror_profile()==MIRROR_HD60);
    puts("PASS TV model, AirPlay version, fallback and explicit mirroring settings");
}
