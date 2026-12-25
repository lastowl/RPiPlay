/* Emit a request for independent parsing by plistlib. */
#include <assert.h>
#include "music_command.h"

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1],"key")) {
        char key[512];
        assert(mirror_key_command(key,16)<0);
        int size = mirror_key_command(key,sizeof(key));
        assert(size>0 && fwrite(key,1,size,stdout)==(size_t)size);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1],"seek")) {
        char seek[2048];
        int size = music_command(seek,sizeof(seek),"12345678-1234-4ABC-A000-000000000001",MUSIC_SEEK,83250);
        assert(size>0 && fwrite(seek,1,size,stdout)==(size_t)size);
        return 0;
    }
    if (argc == 2) {
        char volume[1024];
        assert(music_volume_command(volume,64,-15)<0);
        int size = music_volume_command(volume,sizeof(volume),strtof(argv[1],NULL));
        assert(size>0 && fwrite(volume,1,size,stdout)==(size_t)size);
        return 0;
    }
    music_remote_t r;
    music_remote_init(&r);
    plist_t setup = plist_new_dict();
    assert(!music_remote_group(&r,setup));
    plist_dict_set_item(setup,"groupUUID",plist_new_string("not-a-uuid"));
    assert(!music_remote_group(&r,setup));
    assert(!music_remote_ready(&r));
    plist_dict_set_item(setup,"groupUUID",plist_new_string("12345678-1234-4ABC-A000-000000000001"));
    assert(music_remote_group(&r,setup));
    plist_free(setup);
    assert(!music_remote_push(&r,MUSIC_TOGGLE));
    music_remote_connect(&r,1);
    assert(music_remote_ready(&r));
    for (int i=0;i<8;i++) assert(music_remote_push(&r,MUSIC_PAUSE));
    assert(!music_remote_push(&r,MUSIC_NEXT));
    music_remote_clear(&r);
    assert(music_remote_take(&r,0)==MUSIC_NONE);
    assert(music_remote_push(&r,MUSIC_FORWARD));
    assert(music_remote_take(&r,10)==MUSIC_FORWARD);
    assert(music_remote_push(&r,MUSIC_FORWARD));
    assert(music_remote_take(&r,510)==MUSIC_NONE);
    assert(music_remote_take(&r,1100)==MUSIC_NONE);
    assert(music_remote_take(&r,1410)==MUSIC_FORWARD_END);
    assert(music_remote_push(&r,MUSIC_REWIND));
    assert(music_remote_push(&r,MUSIC_REWIND_END));
    assert(music_remote_take(&r,1500)==MUSIC_REWIND);
    assert(music_remote_take(&r,1550)==MUSIC_REWIND_END);
    assert(music_remote_take(&r,1600)==MUSIC_NONE);
    assert(music_remote_push(&r,MUSIC_NEXT));
    music_remote_connect(&r,0);
    music_remote_connect(&r,1);
    assert(music_remote_take(&r,1650)==MUSIC_NONE);
    assert(music_remote_push(&r,MUSIC_PAUSE));
    char wire[2048];
    assert(music_command(wire,32,r.group,MUSIC_NEXT,0)<0);
    int n = music_command(wire,sizeof(wire),r.group,music_remote_take(&r,1700),0);
    assert(n>0 && (size_t)n<sizeof(wire));
    assert(fwrite(wire,1,n,stdout)==(size_t)n);
    /* Taps: ten seconds each, adding up, inside the song. */
    uint32_t ms = 0;
    assert(!music_remote_take_seek(&r,&ms));
    assert(music_remote_skip(&r,MUSIC_SKIP_FORWARD,60000,200000,1,10000));
    assert(music_remote_take_seek(&r,&ms) && ms==70000 && !music_remote_take_seek(&r,&ms));
    assert(music_remote_skip(&r,MUSIC_SKIP_FORWARD,-1,200000,1,10500));      /* not reported yet */
    assert(music_remote_skip(&r,MUSIC_SKIP_FORWARD,60800,200000,0,11000));
    assert(music_remote_take_seek(&r,&ms) && ms==90500);
    assert(music_remote_skip(&r,MUSIC_SKIP_BACK,5000,200000,1,20000));
    assert(music_remote_take_seek(&r,&ms) && ms==0);
    assert(music_remote_skip(&r,MUSIC_SKIP_FORWARD,195000,200000,1,30000));
    assert(music_remote_take_seek(&r,&ms) && ms==199000);
    assert(music_remote_skip(&r,MUSIC_SKIP_FORWARD,2147483647,0,1,40000));
    assert(music_remote_take_seek(&r,&ms) && ms==2147483647);
    /* A new track in between: start from its own position. */
    assert(music_remote_push(&r,MUSIC_NEXT));
    assert(music_remote_skip(&r,MUSIC_SKIP_FORWARD,1000,200000,1,40500));
    assert(!music_remote_take_seek(&r,&ms));                 /* keys first */
    assert(music_remote_take(&r,40500)==MUSIC_NEXT);
    assert(music_remote_take_seek(&r,&ms) && ms==11000);
    /* A jump still waiting must not land in the next track. */
    assert(music_remote_skip(&r,MUSIC_SKIP_FORWARD,1000,200000,1,45000));
    assert(music_remote_push(&r,MUSIC_NEXT) && music_remote_take(&r,45000)==MUSIC_NEXT);
    assert(!music_remote_take_seek(&r,&ms));
    /* No position: a short scan that ends by itself. */
    assert(music_remote_skip(&r,MUSIC_SKIP_BACK,-1,0,1,50000));
    assert(music_remote_take(&r,50000)==MUSIC_REWIND && !music_remote_take_seek(&r,&ms));
    assert(music_remote_take(&r,50901)==MUSIC_REWIND_END);
    assert(music_remote_skip(&r,MUSIC_SKIP_BACK,30000,0,1,60000));
    music_remote_connect(&r,0);
    assert(!music_remote_skip(&r,MUSIC_SKIP_BACK,30000,0,1,60000));
    music_remote_connect(&r,1);
    assert(!music_remote_take_seek(&r,&ms));
    /* Full picture requests: kept across a connect, at most one a second. */
    assert(!music_remote_take_key(&r,5000));
    music_remote_want_key(&r,1);
    music_remote_connect(&r,1);
    assert(music_remote_take_key(&r,5000) && !music_remote_take_key(&r,5001));
    music_remote_want_key(&r,1);
    assert(!music_remote_take_key(&r,5999));
    assert(music_remote_take_key(&r,6000) && !music_remote_take_key(&r,9000));
    music_remote_want_key(&r,1);
    music_remote_want_key(&r,0);                     /* it arrived meanwhile */
    assert(!music_remote_take_key(&r,9000));
    MUTEX_DESTROY(r.lock);
    return 0;
}
