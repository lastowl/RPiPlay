/* Local hardware probe. A short-lived root-owned file next to the service
 * binary opts into one test profile. No network settings are changed. */
#ifndef RPIPLAY_MIRROR_TEST_H
#define RPIPLAY_MIRROR_TEST_H
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <string.h>
enum mirror_probe { MIRROR_NORMAL, MIRROR_HD30, MIRROR_HD60, MIRROR_UHD60, MIRROR_UHD30, MIRROR_HEVC60, MIRROR_QHD60 };
/* Overscan-free profiles use the HEVC60 player and AP2 eligibility.
 * A nonzero test width disables overscan in the display offer. */
static enum mirror_probe mirror_read_test_profile(int *full_width, int *retime) {
    if (retime) *retime=0;
    if (full_width) *full_width=0;
    char path[1024], mode[8];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path)-20);
    if (n<=0 || (size_t)n>=sizeof(path)-20) return MIRROR_NORMAL;
    path[n]=0;
    char *slash=strrchr(path,'/');
    if (!slash) return MIRROR_NORMAL;
    strcpy(slash,"/mirror-test");
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) return MIRROR_NORMAL;
    struct stat st;
    n=-1;
    time_t now=time(NULL);
    if (!fstat(fd,&st) && S_ISREG(st.st_mode) && !st.st_uid && !(st.st_mode&022) &&
        st.st_size>0 && st.st_size<=(off_t)sizeof(mode) && st.st_mtime<=now && difftime(now,st.st_mtime)<1200)
        n=read(fd,mode,sizeof(mode));
    close(fd);
    if (n==6 && !memcmp(mode,"qhd60\n",6)) return MIRROR_QHD60;
    if (n==7 && (!memcmp(mode,"full60\n",7) || !memcmp(mode,"full42\n",7))) {
        if (retime && mode[4]=='4') *retime=42;
        if (full_width) *full_width=3840;
        return MIRROR_HEVC60;
    }
    if (n==7 && (!memcmp(mode,"wide60\n",7) || !memcmp(mode,"wide59\n",7))) {
        if (retime) *retime=mode[4]=='5' ? 59 : 0;
        if (full_width) *full_width=3200;
        return MIRROR_HEVC60;
    }
    if (n==6 && !memcmp(mode,"fit60\n",6)) {
        if (full_width) *full_width=3168;
        return MIRROR_HEVC60;
    }
    if (n==6 && !memcmp(mode,"mid60\n",6)) {
        if (full_width) *full_width=3072;
        return MIRROR_HEVC60;
    }
    if (n==7 && !memcmp(mode,"hevc51\n",7)) {
        if (retime) *retime=51;
        return MIRROR_HEVC60;
    }
    if (n==7 && !memcmp(mode,"hevc60\n",7)) return MIRROR_HEVC60;
    if (n==6 && !memcmp(mode,"uhd30\n",6)) return MIRROR_UHD30;
    if (n==6 && !memcmp(mode,"uhd60\n",6)) return MIRROR_UHD60;
    if (n==5 && !memcmp(mode,"hd60\n",5)) return MIRROR_HD60;
    if (n==5 && !memcmp(mode,"hd30\n",5)) return MIRROR_HD30;
    return MIRROR_NORMAL;
}
static inline enum mirror_probe mirror_test_profile(void) {
    return mirror_read_test_profile(NULL, NULL);
}
#ifdef __cplusplus
extern "C" {
#endif
void mirror_profile_init(int ap2);
/* The TV's model as it reports it, empty if it did not. After the init. */
const char *mirror_profile_tv_model(void);
void mirror_profile_refresh(void);
int mirror_profile_width(void);
int mirror_profile_fps(void);
/* Positive values request a fixed rate. Zero preserves the sender clock. */
enum { MIRROR_TIMING_ADAPTIVE = -1 };
int mirror_profile_timing(void);
int mirror_profile_fallback(void);
int mirror_playback_error(const char *message);
enum mirror_probe mirror_profile(void);
#ifdef __cplusplus
}
#endif
static inline int mirror_hevc_enabled(void) {
    enum mirror_probe profile=mirror_profile();
    return profile==MIRROR_HEVC60 || profile==MIRROR_QHD60;
}
#endif
