#include <assert.h>
#include <locale.h>
#include "audio_volume.h"

#define SET(body) audio_volume_parse(body, sizeof(body)-1, &v)
#define GET(body) audio_volume_query(body, sizeof(body)-1)

int main(void) {
    float v = 42;
    assert(!SET("") && !SET("progress: 1/2/3\r\n") && !SET("volumeX: -9"));
    assert(!audio_volume_parse(NULL, 0, &v));
    assert(audio_volume_parse(NULL, 1, &v) == -1);
    assert(audio_volume_parse("volume: 0", 9, NULL) == -1);
    assert(audio_volume_parse("volume: 0", 65537, &v) == -1);
    assert(!GET("volume: 0\r\n") && !GET("volume\nvolume") && !GET("volume\0"));
    assert(GET("volume\r\n") && GET("progress\r\nvolume\nother"));
    assert(GET("other\n\tvolume \t"));
    assert(!GET("other-volume") && !GET("volume\r"));
    const char *bad[] = {
        "volume", "volume:", "volume: -", "volume: .", "volume: -1.",
        "volume: +1", "volume: 0.00000000001", "volume: -30.00000000001",
        "volume: -31", "volume: -143", "volume: -144.00000001", "volume: -145",
        "volume: NaN", "volume: -Inf", "volume: -1e2", "volume: -0x1",
        "volume: -0,1", "volume: -2 dB", "volume: 0\nvolume: -144",
        "volume: -1\rprogress: 1/2/3", "volume: -9999999999999999999999999999999999"
    };
    for (size_t i=0; i<sizeof(bad)/sizeof(*bad); ++i)
        assert(audio_volume_parse(bad[i], strlen(bad[i]), &v) == -1 && v == 42);
    assert(SET("volume: -2\0junk") == -1 && v == 42);
    assert(SET("volume: -144.000000\r\n") == 1 && v == -144);
    assert(SET("volume: -30") == 1 && v == -30);
    assert(SET("volume:-0.0") == 1 && v == 0);
    assert(SET("volume: 0\r\nprogress: 1/2/3") == 1 && v == 0);
    const char exact[] = {'v','o','l','u','m','e',':','-','5'};
    assert(audio_volume_parse(exact, sizeof(exact), &v) == 1 && v == -5);
    setlocale(LC_NUMERIC, "fr_FR.UTF-8"); /* if available */
    assert(SET("progress: 1/2/3\r\nvolume:\t-11.875 \r\nother: 123") == 1 && v == -11.875f);
    assert(SET("volume: -1,5") == -1 && v == -11.875f);
    return 0;
}
