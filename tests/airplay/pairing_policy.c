/* Disposable controller records only. Run the three stages as separate processes. */
#include <assert.h>
#include "hap_pairing.c"

/* In-memory controller for the receiver's six-message setup exchange.
 * Derive the controller proof solely from the M2 wire fields and test code. */
static int controller_proof(const char *code, const uint8_t *m2, size_t len,
                            uint8_t *m3, uint8_t expected[64], uint8_t key[64], int *keylen) {
    uint8_t salt[32], pub[NG_LEN], A[NG_LEN], B[NG_LEN], nb[NG_LEN], gb[NG_LEN];
    uint8_t digest[64], mix[64], user[64], secret[NG_LEN], proof[64], inner[64];
    int found, sl = tlv8_get(m2,len,T_SALT,salt,sizeof salt,&found);
    int bl = tlv8_get(m2,len,T_PUBLICKEY,pub,sizeof pub,&found);
    assert(sl > 0 && bl > 0 && tlv_state(m2,len)==2);
    BN_CTX *ctx = BN_CTX_new();
    assert(ctx);
    BN_CTX_start(ctx);
    BIGNUM *N = NULL, *g = BN_CTX_get(ctx), *a = BN_CTX_get(ctx);
    BIGNUM *x = BN_CTX_get(ctx), *u = BN_CTX_get(ctx), *k = BN_CTX_get(ctx);
    BIGNUM *t = BN_CTX_get(ctx), *server = BN_CTX_get(ctx);
    assert(server && BN_hex2bn(&N,N3072_HEX) && BN_set_word(g,5));
    assert(BN_rand(a,256,BN_RAND_TOP_ONE,BN_RAND_BOTTOM_ANY));
    assert(BN_mod_exp(t,g,a,N,ctx));
    bpad(t,A);
    int al = BN_num_bytes(t);
    const uint8_t *ap = A + NG_LEN - al;
    assert(BN_bin2bn(pub,bl,server));
    bpad(server,B);
    bpad(N,nb);
    bpad(g,gb);
    const int padded[] = {NG_LEN,NG_LEN};
    hash_parts(digest,(const uint8_t *[]){nb,gb},padded,2);
    assert(BN_bin2bn(digest,64,k));
    hash_parts(digest,(const uint8_t *[]){A,B},padded,2);
    assert(BN_bin2bn(digest,64,u));
    hash_parts(digest,(const uint8_t *[]){(const uint8_t *)"Pair-Setup:",(const uint8_t *)code},
               (int[]){11,(int)strlen(code)},2);
    int il = hmin(digest,inner);
    hash_parts(digest,(const uint8_t *[]){salt,inner},(int[]){sl,il},2);
    assert(BN_bin2bn(digest,64,x));
    /* S = (B - k*g^x)^(a+u*x) mod N */
    assert(BN_mod_exp(t,g,x,N,ctx) && BN_mod_mul(t,k,t,N,ctx));
    assert(BN_mod_sub(t,server,t,N,ctx) && BN_mul(u,u,x,ctx) && BN_add(u,u,a));
    assert(BN_mod_exp(t,t,u,N,ctx));
    int bytes = bmin(t,secret);
    hash1(digest,secret,bytes);
    int kl = hmin(digest,key);
    hash1(digest,nb,NG_LEN);
    hash1(inner,gb+NG_LEN-1,1);
    for (int i=0;i<64;i++) digest[i]^=inner[i];
    int ml = hmin(digest,mix);
    hash1(digest,(const uint8_t *)"Pair-Setup",10);
    int ul = hmin(digest,user);
    hash_parts(proof,(const uint8_t *[]){mix,user,salt,ap,pub,key},(int[]){ml,ul,sl,al,bl,kl},6);
    hash_parts(expected,(const uint8_t *[]){ap,proof,key},(int[]){al,64,kl},3);
    BN_free(N);
    BN_CTX_end(ctx);
    BN_CTX_free(ctx);
    int n = tlv8_add_u8(m3,1024,0,T_STATE,3);
    n = tlv8_add(m3,1024,n,T_PUBLICKEY,ap,al);
    n = tlv8_add(m3,1024,n,T_PROOF,proof,64);
    assert(n>0);
    *keylen = kl;
    return n;
}

static void full_setup(hap_pairing_t *h, pairing_t *controller, const uint8_t id[128],
                       const char *code, int reject) {
    uint8_t m1[] = {6,1,1,0,1,0}, req[1024], res[1600], sub[512], enc[528];
    uint8_t expected[64], proof[64], shared[64], key[32], nonce[12]={0};
    uint8_t data[192], sig[64], pub[32], readback[32];
    int found, cl = (int)strlen(code);
    size_t len;
    assert(!hap_pairing_setup(h,code,cl,1,0,m1,sizeof m1,res,sizeof res,&len));
    int kl, request_len = controller_proof(reject ? "fixture-wrong" : code,res,len,req,expected,shared,&kl);
    int r = hap_pairing_setup(h,code,cl,1,0,req,request_len,res,sizeof res,&len);
    if (reject) {
        assert(r<0 && store_get(h,id,128,readback)<0);
        return;
    }
    assert(!r && tlv_state(res,len)==4);
    assert(tlv8_get(res,len,T_PROOF,proof,64,&found)==64 && !memcmp(proof,expected,64));
    hkdf_sha512(shared,kl,(const uint8_t *)PS_ENC_SALT,sizeof PS_ENC_SALT-1,
                (const uint8_t *)PS_ENC_INFO,sizeof PS_ENC_INFO-1,key,32);
    hkdf_sha512(shared,kl,(const uint8_t *)PS_CTRL_SALT,sizeof PS_CTRL_SALT-1,
                (const uint8_t *)PS_CTRL_INFO,sizeof PS_CTRL_INFO-1,data,32);
    pairing_get_public_key(controller,pub);
    memcpy(data+32,id,128);
    memcpy(data+160,pub,32);
    pairing_sign(controller,sig,data,sizeof data);
    int n = tlv8_add(sub,sizeof sub,0,T_IDENTIFIER,id,128);
    n = tlv8_add(sub,sizeof sub,n,T_PUBLICKEY,pub,32);
    n = tlv8_add(sub,sizeof sub,n,T_SIGNATURE,sig,64);
    memcpy(nonce+4,"PS-Msg05",8);
    assert(chacha20_poly1305_encrypt(key,nonce,sub,n,enc,enc+n)==n);
    int size = tlv8_add_u8(req,sizeof req,0,T_STATE,5);
    size = tlv8_add(req,sizeof req,size,T_ENC,enc,n+16);
    assert(!hap_pairing_setup(h,code,cl,1,0,req,size,res,sizeof res,&len));
    assert(tlv_state(res,len)==6);
    int el = tlv8_get(res,len,T_ENC,enc,sizeof enc,&found);
    assert(el>16);
    memcpy(nonce+4,"PS-Msg06",8);
    n = chacha20_poly1305_decrypt(key,nonce,enc,el-16,enc+el-16,sub);
    assert(n>0 && tlv8_get(sub,n,T_IDENTIFIER,data+32,128,&found)==7);
    assert(!memcmp(data+32,"fixture",7));
    assert(tlv8_get(sub,n,T_PUBLICKEY,data+39,32,&found)==32);
    assert(tlv8_get(sub,n,T_SIGNATURE,sig,64,&found)==64);
    hkdf_sha512(shared,kl,(const uint8_t *)PS_ACC_SALT,sizeof PS_ACC_SALT-1,
                (const uint8_t *)PS_ACC_INFO,sizeof PS_ACC_INFO-1,data,32);
    ed25519_key_t *acc = ed25519_key_from_raw(data+39);
    assert(ed25519_verify(sig,64,data,71,acc)==1);
    ed25519_key_destroy(acc);
    assert(!store_get(h,id,128,readback) && !memcmp(readback,pub,32));
}

static void setup_policy(hap_pairing_t *h) {
    uint8_t normal[] = {6,1,1,0,1,0};
    uint8_t transient[] = {6,1,1,0,1,0,19,1,16};
    uint8_t wide_flags[] = {6,1,1,0,1,0,19,4,16,0,0,0};
    uint8_t out[1600];
    size_t len;
    assert(hap_pairing_setup(h,"",0,1,0,normal,sizeof normal,out,sizeof out,&len) < 0);
    assert(hap_pairing_setup(h,"1234",4,1,1,normal,sizeof normal,out,sizeof out,&len) < 0);
    assert(hap_pairing_setup(h,"demo-pass",9,1,0,transient,sizeof transient,out,sizeof out,&len) < 0);
    assert(hap_pairing_setup(h,"1234",4,1,0,wide_flags,sizeof wide_flags,out,sizeof out,&len) < 0);
    assert(!hap_pairing_setup(h,"",0,0,1,normal,sizeof normal,out,sizeof out,&len));
    assert(len && hap_pairing_is_transient(h));
    assert(!hap_pairing_setup(h,"1234",4,1,0,normal,sizeof normal,out,sizeof out,&len));
    assert(len && !hap_pairing_is_transient(h));
    assert(!hap_pairing_setup(h,"demo-pass",9,1,0,normal,sizeof normal,out,sizeof out,&len));
    assert(len && !hap_pairing_is_transient(h));
}

/* Exercise Pair Verify in memory against our own throwaway controller. */
static void verify_controller(hap_pairing_t *h, pairing_t *controller,
                             const uint8_t id[128], int expected) {
    x25519_key_t *sender = x25519_key_generate();
    uint8_t client[32], server[32], shared[32], key[32], request[512], response[512];
    uint8_t signed_data[192], signature[64], sub[256], enc[272], nonce[12] = {0};
    size_t len;
    int found;
    x25519_key_get_raw(client,sender);
    int n = tlv8_add_u8(request,sizeof request,0,T_STATE,1);
    n = tlv8_add(request,sizeof request,n,T_PUBLICKEY,client,32);
    assert(!hap_pairing_verify(h,request,n,response,sizeof response,&len));
    assert(tlv8_get(response,len,T_PUBLICKEY,server,32,&found)==32);
    x25519_key_t *other = x25519_key_from_raw(server);
    x25519_derive_secret(shared,sender,other);
    x25519_key_destroy(other);
    x25519_key_destroy(sender);
    hkdf_sha512(shared,32,(const uint8_t *)PV_ENC_SALT,sizeof PV_ENC_SALT-1,
                (const uint8_t *)PV_ENC_INFO,sizeof PV_ENC_INFO-1,key,32);
    memcpy(signed_data,client,32);
    memcpy(signed_data+32,id,128);
    memcpy(signed_data+160,server,32);
    pairing_sign(controller,signature,signed_data,sizeof signed_data);
    n = tlv8_add(sub,sizeof sub,0,T_IDENTIFIER,id,128);
    n = tlv8_add(sub,sizeof sub,n,T_SIGNATURE,signature,64);
    memcpy(nonce+4,"PV-Msg03",8);
    assert(chacha20_poly1305_encrypt(key,nonce,sub,n,enc,enc+n)==n);
    int size = tlv8_add_u8(request,sizeof request,0,T_STATE,3);
    size = tlv8_add(request,sizeof request,size,T_ENC,enc,n+16);
    int result = hap_pairing_verify(h,request,size,response,sizeof response,&len);
    assert((result==0)==expected);
    int bytes = hap_pairing_get_shared(h,key,sizeof key);
    if (expected) assert(bytes==32 && !memcmp(key,shared,32));
    else assert(bytes<0);
}

static void signed_reconnect(pairing_t *accessory, pairing_t *controller,
                             const uint8_t id[128], int expected) {
    hap_pairing_t *h = hap_pairing_init(accessory,"fixture");
    verify_controller(h,controller,id,expected);
    hap_pairing_destroy(h);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    assert(!setenv("RPIPLAY_HAP_PAIRS","./fixture-pairs",1));
    uint8_t a[128] = {1}, b[] = {2}, first[32], second[32] = {4}, key[32], out[512];
    size_t len;
    int generated;
    pairing_t *accessory = pairing_init_generate("", "./fixture-receiver.pem", &generated);
    pairing_t *controller = pairing_init_generate("", "./fixture-sender.pem", &generated);
    pairing_t *original = pairing_init_generate("", "./fixture-original.pem", &generated);
    pairing_get_public_key(original,first);
    pairing_get_public_key(controller,second);
    assert(memcmp(first,second,32));
    hap_pairing_t *h = hap_pairing_init(accessory,"fixture");
    assert(h);
    if (!strcmp(argv[1],"create")) {
        assert(access("./fixture-pairs",F_OK) < 0 && errno == ENOENT);
        setup_policy(h);
        full_setup(h,original,a,"1234",1);
        full_setup(h,original,a,"1234",0);
        puts("PASS PIN-once setup and wrong-code rejection");
        assert(!hap_pairing_add(h,b,sizeof b,first));
        signed_reconnect(accessory,original,a,1);
        assert(!remember_controller(h,a,sizeof a,second));
        signed_reconnect(accessory,original,a,0);
    } else if (!strcmp(argv[1],"restart")) {
        assert(!store_get(h,a,sizeof a,key) && !memcmp(key,second,32));
        assert(!hap_pairing_list(h,out,sizeof out,&len) && len==130+34+3+34+3);
        hap_pairing_t *once = hap_pairing_init(accessory,"fixture");
        hap_pairing_session_only(once);
        assert(store_get(once,a,sizeof a,key)<0);
        full_setup(once,original,a,"4321",0);
        verify_controller(once,original,a,1);
        puts("PASS session-only PIN setup and verification");
        assert(!store_get(once,a,sizeof a,key) && !memcmp(key,first,32));
        assert(hap_pairing_add(once,b,sizeof b,second)<0);
        assert(hap_pairing_remove(once,b,sizeof b)<0);
        assert(hap_pairing_list(once,out,sizeof out,&len)<0);
        hap_pairing_destroy(once);
        once = hap_pairing_init(accessory,"fixture");
        hap_pairing_session_only(once);
        assert(store_get(once,a,sizeof a,key)<0);
        full_setup(once,original,a,"fixture-password",1);
        full_setup(once,original,a,"fixture-password",0);
        verify_controller(once,original,a,1);
        puts("PASS password setup, verification and rejection");
        hap_pairing_destroy(once);
        assert(!store_get(h,a,sizeof a,key) && !memcmp(key,second,32));
        signed_reconnect(accessory,original,a,0);
        signed_reconnect(accessory,controller,a,1);
        assert(!hap_pairing_remove(h,a,sizeof a));
        signed_reconnect(accessory,controller,a,0);
    } else {
        assert(!strcmp(argv[1],"after-removal"));
        signed_reconnect(accessory,controller,a,0);
        assert(!unlink("./fixture-original.pem"));
        assert(!unlink("./fixture-sender.pem"));
        assert(!unlink("./fixture-receiver.pem"));
        assert(store_get(h,a,sizeof a,key)<0);
        assert(!store_get(h,b,sizeof b,key) && !memcmp(key,first,32));
        assert(!hap_pairing_remove(h,b,sizeof b));
        assert(!hap_pairing_list(h,out,sizeof out,&len) && len==3);
        assert(!unlink("./fixture-pairs"));
        strcpy(h->store,"./missing-directory/pairs");
        assert(hap_pairing_add(h,b,sizeof b,first)<0);
    }
    hap_pairing_destroy(h);
    pairing_destroy(original);
    pairing_destroy(controller);
    pairing_destroy(accessory);
    puts(argv[1]);
    return 0;
}
