// object.c — Content-addressable object store
//
// Every piece of data (file contents, directory listings, commits) is stored
// as an "object" named by its SHA-256 hash. Objects are stored under
// .pes/objects/XX/YYYYYY... where XX is the first two hex characters of the
// hash (directory sharding).
//
// PROVIDED functions: compute_hash, object_path, object_exists, hash_to_hex, hex_to_hash
// TODO functions:     object_write, object_read

#include "pes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>

// ─── Portable SHA-256 (no external dependency) ───────────────────────────────
// Based on the FIPS 180-4 specification.

static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,
    0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
    0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,
    0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,
    0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,
    0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define ROR32(x,n) (((x)>>(n))|((x)<<(32-(n))))
#define CH(e,f,g)  (((e)&(f))^(~(e)&(g)))
#define MAJ(a,b,c) (((a)&(b))^((a)&(c))^((b)&(c)))
#define EP0(a)  (ROR32(a,2)^ROR32(a,13)^ROR32(a,22))
#define EP1(e)  (ROR32(e,6)^ROR32(e,11)^ROR32(e,25))
#define SIG0(x) (ROR32(x,7)^ROR32(x,18)^((x)>>3))
#define SIG1(x) (ROR32(x,17)^ROR32(x,19)^((x)>>10))

static void sha256_block(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64], a,b,c,d,e,f,g,h,t1,t2;
    for (int i=0;i<16;i++)
        w[i]=((uint32_t)block[i*4]<<24)|((uint32_t)block[i*4+1]<<16)|
             ((uint32_t)block[i*4+2]<<8)|(uint32_t)block[i*4+3];
    for (int i=16;i<64;i++)
        w[i]=SIG1(w[i-2])+w[i-7]+SIG0(w[i-15])+w[i-16];
    a=state[0];b=state[1];c=state[2];d=state[3];
    e=state[4];f=state[5];g=state[6];h=state[7];
    for (int i=0;i<64;i++){
        t1=h+EP1(e)+CH(e,f,g)+K256[i]+w[i];
        t2=EP0(a)+MAJ(a,b,c);
        h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
    }
    state[0]+=a;state[1]+=b;state[2]+=c;state[3]+=d;
    state[4]+=e;state[5]+=f;state[6]+=g;state[7]+=h;
}

static void sha256_compute(const void *data, size_t len, uint8_t out[32]) {
    uint32_t state[8]={
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    const uint8_t *d=(const uint8_t*)data;
    uint8_t block[64];
    size_t remaining=len;

    /* full blocks */
    while(remaining>=64){
        sha256_block(state,d);
        d+=64; remaining-=64;
    }
    /* final block(s) with padding */
    memcpy(block,d,remaining);
    block[remaining]=0x80;
    if(remaining<56){
        memset(block+remaining+1,0,55-remaining);
    } else {
        memset(block+remaining+1,0,63-remaining);
        sha256_block(state,block);
        memset(block,0,56);
    }
    uint64_t bit_len=(uint64_t)len*8;
    for(int i=0;i<8;i++) block[63-i]=(uint8_t)(bit_len>>(i*8));
    sha256_block(state,block);

    for(int i=0;i<8;i++){
        out[i*4+0]=(uint8_t)(state[i]>>24);
        out[i*4+1]=(uint8_t)(state[i]>>16);
        out[i*4+2]=(uint8_t)(state[i]>>8);
        out[i*4+3]=(uint8_t)(state[i]);
    }
}

// ─── PROVIDED ────────────────────────────────────────────────────────────────

void hash_to_hex(const ObjectID *id, char *hex_out) {
    for (int i = 0; i < HASH_SIZE; i++)
        sprintf(hex_out + i * 2, "%02x", id->hash[i]);
    hex_out[HASH_HEX_SIZE] = '\0';
}

int hex_to_hash(const char *hex, ObjectID *id_out) {
    if (strlen(hex) < HASH_HEX_SIZE) return -1;
    for (int i = 0; i < HASH_SIZE; i++) {
        unsigned int byte;
        if (sscanf(hex + i * 2, "%2x", &byte) != 1) return -1;
        id_out->hash[i] = (uint8_t)byte;
    }
    return 0;
}

void compute_hash(const void *data, size_t len, ObjectID *id_out) {
    sha256_compute(data, len, id_out->hash);
}

// Get the filesystem path where an object should be stored.
void object_path(const ObjectID *id, char *path_out, size_t path_size) {
    char hex[HASH_HEX_SIZE + 1];
    hash_to_hex(id, hex);
    snprintf(path_out, path_size, "%s/%.2s/%s", OBJECTS_DIR, hex, hex + 2);
}

int object_exists(const ObjectID *id) {
    char path[512];
    object_path(id, path, sizeof(path));
    return access(path, F_OK) == 0;
}

// ─── Helpers ─────────────────────────────────────────────────────────────────

static const char *type_to_str(ObjectType type) {
    switch (type) {
        case OBJ_BLOB:   return "blob";
        case OBJ_TREE:   return "tree";
        case OBJ_COMMIT: return "commit";
        default:         return "blob";
    }
}

static int str_to_type(const char *str, ObjectType *type_out) {
    if (strncmp(str, "blob",   4) == 0) { *type_out = OBJ_BLOB;   return 0; }
    if (strncmp(str, "tree",   4) == 0) { *type_out = OBJ_TREE;   return 0; }
    if (strncmp(str, "commit", 6) == 0) { *type_out = OBJ_COMMIT; return 0; }
    return -1;
}

// ─── Implementation ──────────────────────────────────────────────────────────

// Write an object to the store.
// Format: "<type> <size>\0<data>"
// Returns 0 on success, -1 on error.
int object_write(ObjectType type, const void *data, size_t len, ObjectID *id_out) {
    // Build header
    char header[64];
    int hdr_len = snprintf(header, sizeof(header), "%s %zu", type_to_str(type), len);

    // Combine header + '\0' + data into one buffer
    size_t full_len = (size_t)hdr_len + 1 + len;
    uint8_t *full = malloc(full_len);
    if (!full) return -1;

    memcpy(full, header, (size_t)hdr_len);
    full[hdr_len] = '\0';
    memcpy(full + hdr_len + 1, data, len);

    // Compute SHA-256 of full object
    compute_hash(full, full_len, id_out);

    // Deduplication
    if (object_exists(id_out)) { free(full); return 0; }

    // Build shard directory
    char hex[HASH_HEX_SIZE + 1];
    hash_to_hex(id_out, hex);

    char shard_dir[256];
    snprintf(shard_dir, sizeof(shard_dir), "%s/%.2s", OBJECTS_DIR, hex);
    mkdir(shard_dir, 0755);

    // Paths
    char final_path[512];
    object_path(id_out, final_path, sizeof(final_path));
    char tmp_path[520];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);

    // Write temp file
    int fd = open(tmp_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) { free(full); return -1; }

    ssize_t written = write(fd, full, full_len);
    free(full);
    if (written < 0 || (size_t)written != full_len) {
        close(fd); unlink(tmp_path); return -1;
    }

    // Sync + atomic rename
    if (fsync(fd) != 0) { close(fd); unlink(tmp_path); return -1; }
    close(fd);
    if (rename(tmp_path, final_path) != 0) { unlink(tmp_path); return -1; }

    // Sync directory
    int dir_fd = open(shard_dir, O_RDONLY);
    if (dir_fd >= 0) { fsync(dir_fd); close(dir_fd); }

    return 0;
}

// Read an object from the store. Verifies integrity via hash.
// Caller must free(*data_out).
// Returns 0 on success, -1 on error.
int object_read(const ObjectID *id, ObjectType *type_out, void **data_out, size_t *len_out) {
    char path[512];
    object_path(id, path, sizeof(path));

    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (file_size <= 0) { fclose(f); return -1; }

    uint8_t *buf = malloc((size_t)file_size);
    if (!buf) { fclose(f); return -1; }

    if (fread(buf, 1, (size_t)file_size, f) != (size_t)file_size) {
        free(buf); fclose(f); return -1;
    }
    fclose(f);

    // Integrity check
    ObjectID computed;
    compute_hash(buf, (size_t)file_size, &computed);
    if (memcmp(computed.hash, id->hash, HASH_SIZE) != 0) {
        free(buf); return -1;
    }

    // Parse header
    uint8_t *null_byte = memchr(buf, '\0', (size_t)file_size);
    if (!null_byte) { free(buf); return -1; }

    if (str_to_type((char *)buf, type_out) != 0) { free(buf); return -1; }

    // Extract data
    uint8_t *data_start = null_byte + 1;
    size_t data_len = (size_t)file_size - (size_t)(data_start - buf);

    uint8_t *out = malloc(data_len + 1); // +1 for safety null-termination
    if (!out) { free(buf); return -1; }

    memcpy(out, data_start, data_len);
    out[data_len] = '\0';
    *data_out = out;
    *len_out  = data_len;

    free(buf);
    return 0;
}
