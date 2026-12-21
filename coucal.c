/* ------------------------------------------------------------ */
/*
Coucal, Cuckoo hashing-based hashtable with stash area.
Copyright (C) 2013-2014 Xavier Roche (https://www.httrack.com/)
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
this list of conditions and the following disclaimer in the documentation
and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its contributors
may be used to endorse or promote products derived from this software without
specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdarg.h>
#include <inttypes.h>

#include "coucal.h"

/* We use murmur hashing by default, even if md5 can be a good candidate,
   for its quality regarding diffusion and collisions.
   MD5 is slower than other hashing functions, but is known to be an excellent
   hashing function. FNV-1 is generally good enough for this purpose, too, but
   the performance gain is not sufficient to use it by default.

   On several benchmarks, both MD5 and FNV were quite good (0.45 cuckoo moved
   on average for each new item inserted in the hashtable), but FNV-1 was more
   prone to mutual collisions (creating cycles requiring stash handling), and
   was causing the stash area to be more filled than the MD5 variant.

   Simpler hashing functions, such as rolling hashes (LCG) were also tested,
   but with collision rate and diffusion were terrible.

   [ On a 10M key tests, both variants acheived 0.45 cuckoo/add ration,
     but the FNV-1 variant collided 11 times with a maximum stash area
     filled with 4 entries ; whereas the MD5 variant did only collide
     once ]
*/
#if (!defined(HTS_INTHASH_USES_MD5) &&                                         \
     !defined(HTS_INTHASH_USES_OPENSSL_MD5) &&                                 \
     !defined(HTS_INTHASH_USES_MURMUR) && !defined(HTS_INTHASH_USES_FNV1) &&   \
     !defined(HTS_INTHASH_USES_SIPHASH))
/* A random key stops inputs chosen to collide. */
#define HTS_INTHASH_USES_SIPHASH 1
#endif

/* Dispatch includes */
#if (defined(HTS_INTHASH_USES_MURMUR))
#include "murmurhash3.h"
#elif (defined(HTS_INTHASH_USES_MD5))
#include "md5.h"
#define HashMD5Init(CTX, FLAG) MD5Init(CTX, FLAG)
#define HashMD5Update(CTX, DATA, SIZE) MD5Update(CTX, DATA, SIZE)
#define HashMD5Final(DIGEST, CTX) MD5Final(DIGEST, CTX)
#define HashMD5Context MD5CTX
#elif (defined(HTS_INTHASH_USES_OPENSSL_MD5))
/* OpenSSL's low-level MD5_Init/Update/Final were deprecated in OpenSSL 3.0;
   drive MD5 through the EVP interface instead. HashMD5Context is the context
   pointer, so the &ctx passed at the call sites is EVP_MD_CTX** -- Init
   allocates it, Final digests and frees it. */
#include <openssl/evp.h>
#define HashMD5Context EVP_MD_CTX *
/* EVP_MD_CTX_new() allocates and can return NULL under OOM (the low-level
   MD5_Init it replaces could not fail). Guard it the same way coucal guards
   every other allocation -- coucal_assert() routes NULL through the fatal
   handler / abort() -- so we never dereference a NULL ctx in EVP_DigestInit_ex. */
#define HashMD5Init(CTX, FLAG) \
  (coucal_assert(NULL, (*(CTX) = EVP_MD_CTX_new()) != NULL), \
   EVP_DigestInit_ex(*(CTX), EVP_md5(), NULL))
#define HashMD5Update(CTX, DATA, SIZE) EVP_DigestUpdate(*(CTX), DATA, SIZE)
#define HashMD5Final(DIGEST, CTX) \
  do { \
    unsigned int md5len_ = 0; \
    EVP_DigestFinal_ex(*(CTX), DIGEST, &md5len_); \
    EVP_MD_CTX_free(*(CTX)); \
  } while (0)
#elif (defined(HTS_INTHASH_USES_FNV1))
/* FNV-1 is computed inline in coucal_hash_data(); no external header needed. */
#elif (defined(HTS_INTHASH_USES_SIPHASH))
#ifdef _WIN32
#include <windows.h>
/* <stdlib.h> declares rand_s() only under _CRT_RAND_S. */
extern int __cdecl rand_s(unsigned int *value);
#else
#include <pthread.h>
#include <time.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) ||       \
    defined(__OpenBSD__) || defined(__DragonFly__)
#define COUCAL_HAVE_ARC4RANDOM
#elif defined(__GLIBC__) &&                                                    \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))
#include <sys/random.h>
#define COUCAL_HAVE_GETRANDOM
#endif
#endif
#else
#error "No hash method defined"
#endif

/** First stash capacity ; a stash half that full grows a table 1/8 full. **/
#define STASH_SIZE 16

/** Minimum value for lg_size. **/
#define MIN_LG_SIZE 4

/** Minimum value for pool.capacity. **/
#define MIN_POOL_CAPACITY 256

/* 64-bit constant */
#if (defined(WIN32))
#define UINT_64_CONST(X) ((uint64_t) (X))
#elif (defined(_LP64) || defined(__x86_64__) \
       || defined(__powerpc64__) || defined(__64BIT__))
#define UINT_64_CONST(X) ((uint64_t) X##UL)
#else
#define UINT_64_CONST(X) ((uint64_t) X##ULL)
#endif

/* printf length modifier for uint64_t. The hand-rolled "ld"/"lld" guess broke
   on LP64 platforms where uint64_t is unsigned long long rather than unsigned
   long (e.g. Apple arm64), tripping clang -Wformat. PRIu64 matches uint64_t
   exactly everywhere; all UINT_64_FORMAT arguments are (uint64_t)-cast counts. */
#define UINT_64_FORMAT PRIu64

/* printf length modifier for a coucal_hashkey printed in hex (debug traces).
   A bare "%x" only matches a 32-bit hashkey; on COUCAL_HASH_SIZE==64 the
   argument is 64-bit, so those trace sites cast to uint64_t and use this. */
#define UINT_64_HEX_FORMAT PRIx64

/** Hashtable. **/
struct struct_coucal {
  /** Hashtable items. **/
  coucal_item *items;

  /** Log-2 of the hashtable size. **/
  size_t lg_size;

  /** Number of used items (<= POW2(lg_size)). **/
  size_t used;

  /** Stash area for collisions. **/
  struct {
    /** Stash items ; NULL as long as nothing collided. **/
    coucal_item *items;

    /** Allocated items. **/
    size_t capacity;

    /** Stash size (<= capacity), holes excluded. **/
    size_t size;

    /** Slots in use ; a deletion leaves a hole rather than shifting. **/
    size_t extent;
  } stash;

  /** String pool. **/
  struct {
    /** String buffer. **/
    char *buffer;
    /** Buffer used size (high watermark). **/
    size_t size;
    /** Buffer capacity. **/
    size_t capacity;
    /** Used chars (== size if compacted). **/
    size_t used;
  } pool;

  /** Statistics **/
  struct {
    /** Highest stash.size seen. **/
    size_t max_stash_size;
    /** Number of writes. **/
    size_t write_count;
    /** Number of writes causing an add. **/
    size_t add_count;
    /** Number of cuckoo moved during adds. **/
    size_t cuckoo_moved;
    /** Number of items added to stash. **/
    size_t stash_added;
    /** Number of hashtable rehash/expand operations. **/
    size_t rehash_count;
    /** Number of pool compact operations. **/
    size_t pool_compact_count;
    /** Number of pool realloc operations. **/
    size_t pool_realloc_count;
  } stats;

  /** Settings. **/
  struct {
    /** How to handle values (might be NULL). **/
    struct {
      /** free() **/
      t_coucal_value_freehandler free;
      /** opaque argument **/
      coucal_opaque arg;
    } value;

    /** How to handle names (might be NULL). **/
    struct {
      /** strdup() **/
      t_coucal_duphandler dup;
      /** free() **/
      t_coucal_key_freehandler free;
      /** hash **/
      t_coucal_hasheshandler hash;
      /** comparison **/
      t_coucal_cmphandler equals;
      /** opaque argument **/
      coucal_opaque arg;
    } key;

    /** How to handle fatal assertions (might be NULL). **/
    struct {
      /** logging **/
      t_coucal_loghandler log;
      /** abort() **/
      t_coucal_asserthandler fatal;
      /** opaque argument **/
      coucal_opaque arg;
      /** hashtable name for logging **/
      coucal_key_const name;
    } error;

    /** How to handle pretty-print (debug) (might be NULL). **/
    struct {
      /** key print() **/
      t_coucal_printkeyhandler key;
      /** value print() **/
      t_coucal_printvaluehandler value;
      /** opaque argument **/
      coucal_opaque arg;
    } print;
  } custom;
};

/* Assertion check. */
#define coucal_assert(HASHTABLE, EXP) \
  (void)( (EXP) || (coucal_assert_failed(HASHTABLE, #EXP, __FILE__, __LINE__), 0) )

/* Compiler-specific. */
#ifdef __GNUC__
#define INTHASH_PRINTF_FUN(fmt, arg) __attribute__ ((format (printf, fmt, arg)))
#define INTHASH_UNUSED_FUN __attribute__((unused))
#define INTHASH_INLINE __inline__
#elif (defined(_MSC_VER))
#define INTHASH_PRINTF_FUN(FMT, ARGS)
#define INTHASH_UNUSED_FUN
#define INTHASH_INLINE __inline
#else
#define INTHASH_PRINTF_FUN(FMT, ARGS)
#define INTHASH_UNUSED_FUN
#define INTHASH_INLINE
#endif

/* Logging level. */
static void coucal_log(const coucal hashtable, coucal_loglevel level,
                       const char *format, va_list args)
    INTHASH_PRINTF_FUN(3, 0);
#define DECLARE_LOG_FUNCTION(NAME, LEVEL)                                      \
  static void NAME(const coucal hashtable, const char *format, ...)            \
      INTHASH_PRINTF_FUN(2, 3) INTHASH_UNUSED_FUN;                             \
  static void NAME(const coucal hashtable, const char *format, ...) {          \
    va_list args;                                                              \
    va_start(args, format);                                                    \
    coucal_log(hashtable, LEVEL, format, args);                                \
    va_end(args);                                                              \
  }
/* a compiled-out level must not evaluate its args ; -Wformat still applies */
#define COUCAL_NEVER while (0)
#define COUCAL_NO_LOG COUCAL_NEVER coucal_nolog

/* all levels always compile, tagged unused so consumers need no extra flag */
DECLARE_LOG_FUNCTION(coucal_do_crit, coucal_log_critical)
DECLARE_LOG_FUNCTION(coucal_do_warning, coucal_log_warning)
DECLARE_LOG_FUNCTION(coucal_do_info, coucal_log_info)
DECLARE_LOG_FUNCTION(coucal_do_debug, coucal_log_debug)
DECLARE_LOG_FUNCTION(coucal_do_trace, coucal_log_trace)

/* critical carries assertion failures and is never compiled out */
#define coucal_crit coucal_do_crit

#if COUCAL_LOG_LEVEL >= COUCAL_LOG_WARNING
#define coucal_warning coucal_do_warning
#else
#define coucal_warning COUCAL_NO_LOG
#endif

#if COUCAL_LOG_LEVEL >= COUCAL_LOG_INFO
#define coucal_info coucal_do_info
#else
#define coucal_info COUCAL_NO_LOG
#endif

#if COUCAL_LOG_LEVEL >= COUCAL_LOG_DEBUG
#define coucal_debug coucal_do_debug
#else
#define coucal_debug COUCAL_NO_LOG
#endif

#if COUCAL_LOG_LEVEL >= COUCAL_LOG_TRACE
#define coucal_trace coucal_do_trace
#else
#define coucal_trace COUCAL_NO_LOG
#endif

/* 2**X */
#define POW2(X) ( (size_t) 1 << (X) )

/* the empty string for the string pool ; shared process-wide, hence const */
static const char the_empty_string[1] = {0};

/* global assertion handler */
static t_coucal_asserthandler global_assert_handler = NULL;

/* global assertion handler */
static t_coucal_loghandler global_log_handler = NULL;

/* default assertion handler, if neither hashtable one nor global one 
   were defined */
static void coucal_fail(const char* exp, const char* file, int line) {
  fprintf(stderr, "assertion '%s' failed at %s:%d\n", exp, file, line);
  abort();
}

/* assert failed handler. */
static void coucal_assert_failed(const coucal hashtable, const char* exp, const char* file, int line) {
  const char *const name = coucal_get_name(hashtable);
  coucal_crit(hashtable, "hashtable %s: %s failed at %s:%d", 
    name != NULL ? name : "<unknown>", exp, file, line);
  if (hashtable != NULL && hashtable->custom.error.fatal != NULL) {
    hashtable->custom.error.fatal(hashtable->custom.error.arg, exp, file, line);
  } else if (global_assert_handler != NULL) {
    global_assert_handler(hashtable, exp, file, line);
  } else {
    coucal_fail(exp, file, line);
  }
  abort();
}

/* Logging */
static void coucal_log(const coucal hashtable, coucal_loglevel level,
                       const char *format, va_list args) {
  coucal_assert(hashtable, format != NULL);
  if (hashtable != NULL && hashtable->custom.error.log != NULL) {
    hashtable->custom.error.log(hashtable->custom.error.arg, level, format, args);
  } else if (global_log_handler != NULL) {
    global_log_handler(hashtable, level, format, args);
  } else {
    fprintf(stderr, "[%p] ", (void*) hashtable);
    (void) vfprintf(stderr, format, args);
    putc('\n', stderr);
  }
}

/* No logging (should be dropped by the compiler) */
static INTHASH_INLINE void coucal_nolog(const coucal hashtable,
                                        const char *format, ...)
    INTHASH_PRINTF_FUN(2, 3) INTHASH_UNUSED_FUN;
static INTHASH_INLINE void coucal_nolog(const coucal hashtable, 
                                        const char *format, ...) {
  (void) hashtable;
  (void) format;
}

const char* coucal_get_name(coucal hashtable) {
  /* the assertion path calls this with a NULL table (see HashMD5Init) */
  return hashtable != NULL ? hashtable->custom.error.name : NULL;
}

static void coucal_log_stats(coucal hashtable) {
  const char *const name = coucal_get_name(hashtable);
  const double avg_moved =
      hashtable->stats.add_count != 0
          ? (double) hashtable->stats.cuckoo_moved / hashtable->stats.add_count
          : 0.0;
  /* clang-format off */
  coucal_info(hashtable, "hashtable %s%s%ssummary: "
               "size=%"UINT_64_FORMAT" (lg2=%"UINT_64_FORMAT") "
               "used=%"UINT_64_FORMAT" "
               "stash-size=%"UINT_64_FORMAT" "
               "pool-size=%"UINT_64_FORMAT" "
               "pool-capacity=%"UINT_64_FORMAT" "
               "pool-used=%"UINT_64_FORMAT" "
               "writes=%"UINT_64_FORMAT" "
               "(new=%"UINT_64_FORMAT") "
               "moved=%"UINT_64_FORMAT " "
               "stashed=%"UINT_64_FORMAT" "
               "max-stash-size=%"UINT_64_FORMAT" "
               "avg-moved=%g "
               "rehash=%"UINT_64_FORMAT" "
               "pool-compact=%"UINT_64_FORMAT" "
               "pool-realloc=%"UINT_64_FORMAT" "
               "memory=%"UINT_64_FORMAT,
               name != NULL ? "\"" : "",
               name != NULL ? name : "",
               name != NULL ? "\" " : "",
               (uint64_t) POW2(hashtable->lg_size),
               (uint64_t) hashtable->lg_size,
               (uint64_t) hashtable->used,
               (uint64_t) hashtable->stash.size,
               (uint64_t) hashtable->pool.size,
               (uint64_t) hashtable->pool.capacity,
               (uint64_t) hashtable->pool.used,
               (uint64_t) hashtable->stats.write_count,
               (uint64_t) hashtable->stats.add_count,
               (uint64_t) hashtable->stats.cuckoo_moved,
               (uint64_t) hashtable->stats.stash_added,
               (uint64_t) hashtable->stats.max_stash_size,
               avg_moved,
               (uint64_t) hashtable->stats.rehash_count,
               (uint64_t) hashtable->stats.pool_compact_count,
               (uint64_t) hashtable->stats.pool_realloc_count,
               (uint64_t) coucal_memory_size(hashtable)
               );
  /* clang-format on */
}

#define SIP_ROTL(X, B) (((X) << (B)) | ((X) >> (64 - (B))))
#define SIP_ROUND(V)                                                           \
  do {                                                                         \
    V[0] += V[1];                                                              \
    V[1] = SIP_ROTL(V[1], 13);                                                 \
    V[1] ^= V[0];                                                              \
    V[0] = SIP_ROTL(V[0], 32);                                                 \
    V[2] += V[3];                                                              \
    V[3] = SIP_ROTL(V[3], 16);                                                 \
    V[3] ^= V[2];                                                              \
    V[0] += V[3];                                                              \
    V[3] = SIP_ROTL(V[3], 21);                                                 \
    V[3] ^= V[0];                                                              \
    V[2] += V[1];                                                              \
    V[1] = SIP_ROTL(V[1], 17);                                                 \
    V[1] ^= V[2];                                                              \
    V[2] = SIP_ROTL(V[2], 32);                                                 \
  } while (0)

static uint64_t sip_load64(const unsigned char *p, size_t n) {
  uint64_t m = 0;
  size_t i;

  for (i = 0; i < n; i++) {
    m |= (uint64_t) p[i] << (8 * i);
  }
  return m;
}

/* Writes SipHash-2-4 of data to out[0], and to out[1] when wide. */
static void siphash24(const uint64_t key[2], const unsigned char *data,
                      size_t size, int wide, uint64_t out[2]) {
  uint64_t v[4];
  const size_t blocks = size / 8;
  size_t i;
  uint64_t m;
  int r;

  v[0] = UINT64_C(0x736f6d6570736575) ^ key[0];
  v[1] = UINT64_C(0x646f72616e646f6d) ^ key[1];
  v[2] = UINT64_C(0x6c7967656e657261) ^ key[0];
  v[3] = UINT64_C(0x7465646279746573) ^ key[1];
  if (wide) {
    v[1] ^= 0xee;
  }
  for (i = 0; i < blocks; i++) {
    m = sip_load64(data + 8 * i, 8);
    v[3] ^= m;
    SIP_ROUND(v);
    SIP_ROUND(v);
    v[0] ^= m;
  }
  m = sip_load64(data + 8 * blocks, size % 8) | ((uint64_t) size << 56);
  v[3] ^= m;
  SIP_ROUND(v);
  SIP_ROUND(v);
  v[0] ^= m;
  v[2] ^= wide ? 0xee : 0xff;
  for (r = 0; r < 4; r++) {
    SIP_ROUND(v);
  }
  out[0] = v[0] ^ v[1] ^ v[2] ^ v[3];
  if (wide) {
    v[1] ^= 0xdd;
    for (r = 0; r < 4; r++) {
      SIP_ROUND(v);
    }
    out[1] = v[0] ^ v[1] ^ v[2] ^ v[3];
  }
}

#undef SIP_ROUND
#undef SIP_ROTL

#if (defined(HTS_INTHASH_USES_SIPHASH))
/* Fill key with 16 bytes from the system's random source. */
static void hash_key_random(uint64_t key[2]) {
#ifdef _WIN32
  unsigned int r[4];
  size_t i;

  for (i = 0; i < 4; i++) {
    coucal_assert(NULL, rand_s(&r[i]) == 0);
  }
  key[0] = ((uint64_t) r[0] << 32) | r[1];
  key[1] = ((uint64_t) r[2] << 32) | r[3];
#elif defined(COUCAL_HAVE_ARC4RANDOM)
  arc4random_buf(key, 2 * sizeof(uint64_t));
#else
  FILE *fp;
  int got;

#if defined(COUCAL_HAVE_GETRANDOM)
  /* needs no file descriptor, so it works in a chroot or past EMFILE */
  if (getrandom(key, 2 * sizeof(uint64_t), 0) ==
      (ssize_t) (2 * sizeof(uint64_t))) {
    return;
  }
#endif
  fp = fopen("/dev/urandom", "rb");
  got = fp != NULL && fread(key, sizeof(uint64_t), 2, fp) == 2;
  if (fp != NULL) {
    fclose(fp);
  }
  /* A weak key beats refusing to hash, but it must not be silent. */
  if (!got) {
    coucal_crit(NULL, "coucal: no random source, the hash key is guessable");
    key[0] = (uint64_t) time(NULL) ^ (uint64_t) (uintptr_t) key;
    key[1] = (uint64_t) clock() ^ (uint64_t) (uintptr_t) &got;
  }
#endif
}

/* The key is per process, because custom hash handlers hash without the table. */
static uint64_t hash_key[2];

#ifdef _WIN32
static INIT_ONCE hash_key_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK hash_key_init(PINIT_ONCE once, PVOID arg, PVOID *ctx) {
  (void) once;
  (void) arg;
  (void) ctx;
  hash_key_random(hash_key);
  return TRUE;
}

static const uint64_t *coucal_hash_key(void) {
  coucal_assert(NULL,
                InitOnceExecuteOnce(&hash_key_once, hash_key_init, NULL, NULL));
  return hash_key;
}
#else
static pthread_once_t hash_key_once = PTHREAD_ONCE_INIT;

static void hash_key_init(void) {
  hash_key_random(hash_key);
}

static const uint64_t *coucal_hash_key(void) {
  coucal_assert(NULL, pthread_once(&hash_key_once, hash_key_init) == 0);
  return hash_key;
}
#endif
#endif

coucal_hashkeys coucal_hash_data_keyed(const uint64_t key[2], const void *data_,
                                       size_t size) {
  const unsigned char *const data = (const unsigned char *) data_;
  coucal_hashkeys hashes;
  uint64_t out[2];

  siphash24(key, data, size, COUCAL_HASH_SIZE == 64, out);
#if (COUCAL_HASH_SIZE == 32)
  hashes.hash1 = (coucal_hashkey) out[0];
  hashes.hash2 = (coucal_hashkey) (out[0] >> 32);
#else
  hashes.hash1 = out[0];
  hashes.hash2 = out[1];
#endif

  /* do not keep identical hashes */
  if (hashes.hash1 == hashes.hash2) {
    hashes.hash2 = ~hashes.hash2;
  }
  return hashes;
}

/* default hash function when key is a regular C-string */
coucal_hashkeys coucal_hash_data(const void *data_, size_t size) {
  const unsigned char *const data = (const unsigned char *) data_;
#if (defined(HTS_INTHASH_USES_SIPHASH))
  return coucal_hash_data_keyed(coucal_hash_key(), data, size);
#elif (defined(HTS_INTHASH_USES_MD5) || defined(HTS_INTHASH_USES_OPENSSL_MD5))
  /* compute a regular MD5 and extract two 32-bit integers */
  HashMD5Context ctx;
  union {
    unsigned char md5digest[16];
#if (COUCAL_HASH_SIZE == 32)
    coucal_hashkeys mhashes[2];
#endif
    coucal_hashkeys hashes;
  } u;
  size_t offset;

  /* compute MD5 ; fed by chunks, as the update size is an unsigned int */
  HashMD5Init(&ctx, 0);
  for (offset = 0; offset < size;) {
    const size_t remaining = size - offset;
    const unsigned int chunk =
        remaining <= 0x10000000 ? (unsigned int) remaining : 0x10000000;
    HashMD5Update(&ctx, data + offset, chunk);
    offset += chunk;
  }
  HashMD5Final(u.md5digest, &ctx);

#if (COUCAL_HASH_SIZE == 32)
  /* mix mix mix */
  u.mhashes[0].hash1 ^= u.mhashes[1].hash1;
  u.mhashes[0].hash2 ^= u.mhashes[1].hash2;
#endif

  /* do not keep identical hashes */
  if (u.hashes.hash1 == u.hashes.hash2) {
    u.hashes.hash2 = ~u.hashes.hash2;
  }

  return u.hashes;
#elif (defined(HTS_INTHASH_USES_MURMUR))
  union {
    uint32_t result[4];
    coucal_hashkeys hashes;
  } u;
  MurmurHash3_x86_128(data, size, 42, &u.result);

#if (COUCAL_HASH_SIZE == 32)
  /* result[1] stays alone, because result[1] ^ result[3] is 0 for short keys */
  u.result[0] ^= u.result[2];
#endif

  /* do not keep identical hashes */
  if (u.hashes.hash1 == u.hashes.hash2) {
    u.hashes.hash2 = ~u.hashes.hash2;
  }

  return u.hashes;
#elif (defined(HTS_INTHASH_USES_FNV1))
  /* compute two Fowler-Noll-Vo hashes (64-bit FNV-1 variant) ;
     each 64-bit hash being XOR-folded into a single 32-bit hash. */
  size_t i;
  coucal_hashkeys hashes;
  uint64_t h1, h2;

  /* FNV-1, 64-bit. */
#define FNV1_PRIME UINT_64_CONST(1099511628211)
#define FNV1_OFFSET_BASIS UINT_64_CONST(14695981039346656037)

  /* compute the hashes ; second variant is using xored data */
  h1 = FNV1_OFFSET_BASIS;
  h2 = ~FNV1_OFFSET_BASIS;
  for(i = 0 ; i < size ; i++) {
    const unsigned char c1 = data[i];
    const unsigned char c2 = ~c1;
    h1 = ( h1 * FNV1_PRIME ) ^ c1;
    h2 = ( h2 * FNV1_PRIME ) ^ c2;
  }

#if (COUCAL_HASH_SIZE == 32)
  /* XOR-folding to improve diffusion (Wikipedia) */
  hashes.hash1 = ( (uint32_t) h1 ^ (uint32_t) ( h1 >> 32 ) );
  hashes.hash2 = ( (uint32_t) h2 ^ (uint32_t) ( h2 >> 32 ) );
#elif (COUCAL_HASH_SIZE == 64)
  /* Direct hashes */
  hashes.hash1 = h1;
  hashes.hash2 = h2;
#else
#error "Unsupported COUCAL_HASH_SIZE"
#endif

#undef FNV1_PRIME
#undef FNV1_OFFSET_BASIS

  /* do not keep identical hashes */
  if (hashes.hash1 == hashes.hash2) {
    hashes.hash2 = ~hashes.hash2;
  }

  return hashes;

#else
#error "Undefined hashing method"
#endif
}

INTHASH_INLINE coucal_hashkeys coucal_hash_string(const char *name) {
  return coucal_hash_data(name, strlen(name));
}

INTHASH_INLINE coucal_hashkeys coucal_calc_hashes(coucal hashtable, 
                                                  coucal_key_const value) {
  return hashtable->custom.key.hash == NULL 
    ? coucal_hash_string(value)
    : hashtable->custom.key.hash(hashtable->custom.key.arg, value);
}

/* position 'pos' is free ? */
static INTHASH_INLINE int coucal_is_free(const coucal hashtable, size_t pos) {
  return hashtable->items[pos].name == NULL;
}

/* compare two keys ; by default using strcmp() */
static INTHASH_INLINE int coucal_equals(coucal hashtable,
                                        coucal_key_const a,
                                        coucal_key_const b) {
  return hashtable->custom.key.equals == NULL
    ? strcmp((const char*) a, (const char*) b) == 0
    : hashtable->custom.key.equals(hashtable->custom.key.arg, a, b);
}

static INTHASH_INLINE int coucal_matches_(coucal hashtable,
                                          const coucal_item *const item,
                                          coucal_key_const name,
                                          const coucal_hashkeys *hashes) {
  return item->name != NULL
    && item->hashes.hash1 == hashes->hash1
    && item->hashes.hash2 == hashes->hash2
    && coucal_equals(hashtable, item->name, name);
}

static INTHASH_INLINE int coucal_matches(coucal hashtable, size_t pos,
                                         coucal_key_const name,
                                         const coucal_hashkeys *hashes) {
  const coucal_item *const item = &hashtable->items[pos];
  return coucal_matches_(hashtable, item, name, hashes);
}

/* compact string pool ; does not necessarily change the capacity */
static void coucal_compact_pool(coucal hashtable, size_t capacity) {
  const size_t hash_size = POW2(hashtable->lg_size);
  size_t i;
  char*const old_pool = hashtable->pool.buffer;
  const size_t old_size = hashtable->pool.size;
  size_t count = 0;

  /* we manage the string pool */
  coucal_assert(hashtable, hashtable->custom.key.dup == NULL);

  /* statistics */
  hashtable->stats.pool_compact_count++;

  /* change capacity now */
  if (hashtable->pool.capacity != capacity) {
    hashtable->pool.capacity = capacity;
  }

  /* realloc */
  hashtable->pool.buffer = malloc(hashtable->pool.capacity);
  hashtable->pool.size = 0;
  hashtable->pool.used = 0;
  if (hashtable->pool.buffer == NULL) {
    coucal_debug(hashtable,
      "** hashtable string pool compaction error: could not allocate "
      "%"UINT_64_FORMAT" bytes", 
      (uint64_t) hashtable->pool.capacity);
    coucal_assert(hashtable, ! "hashtable string pool compaction error");
  }

  /* relocate a string on a different pool */
#define RELOCATE_STRING(S) do {                             \
    if (S != NULL && S != the_empty_string) {               \
      const char *const src = (S);                          \
      char *const dest =                                    \
        &hashtable->pool.buffer[hashtable->pool.size];      \
      const size_t capacity = hashtable->pool.capacity;     \
      char *const max_dest =                                \
        &hashtable->pool.buffer[capacity];                  \
      /* copy string */                                     \
      coucal_assert(hashtable, dest < max_dest);           \
      dest[0] = src[0];                                     \
      {                                                     \
        size_t i;                                           \
        for(i = 1 ; src[i - 1] != '\0' ; i++) {             \
          coucal_assert(hashtable, &dest[i] < max_dest);   \
          dest[i] = src[i];                                 \
        }                                                   \
        /* update pool size */                              \
        hashtable->pool.size += i;                          \
        coucal_assert(hashtable,                           \
                       hashtable->pool.size <= capacity);   \
      }                                                     \
      /* update source */                                   \
      S = dest;                                             \
      count++;                                              \
    }                                                       \
} while(0)

  /* relocate */
  for(i = 0 ; i < hash_size ; i++) {
    RELOCATE_STRING(hashtable->items[i].name);
  }
  for (i = 0; i < hashtable->stash.extent; i++) {
    RELOCATE_STRING(hashtable->stash.items[i].name);
  }

#undef RELOCATE_STRING

  /* compacted (used chars == current size) */
  hashtable->pool.used = hashtable->pool.size;

  /* wipe previous pool */
  free(old_pool);

  coucal_debug(hashtable,
                "compacted string pool for %"UINT_64_FORMAT" strings: "
                "%"UINT_64_FORMAT" bytes => %"UINT_64_FORMAT" bytes",
                (uint64_t) count, (uint64_t) old_size,
                (uint64_t) hashtable->pool.size);
}

/* realloc (expand) string pool ; does not change the compacity */
static void coucal_realloc_pool(coucal hashtable, size_t capacity) {
  const size_t hash_size = POW2(hashtable->lg_size);
  /* keep the old base as an integer: after realloc() the old pointer value is
     indeterminate and must not be used in pointer arithmetic (-Wuse-after-free) */
  const uintptr_t oldbase = (uintptr_t) hashtable->pool.buffer;
  size_t count = 0;

  /* we manage the string pool */
  coucal_assert(hashtable, hashtable->custom.key.dup == NULL);

  /* compact instead ? */
  if (hashtable->pool.used < ( hashtable->pool.size*3 ) / 4) {
    coucal_compact_pool(hashtable, capacity);
    return ;
  }

  /* statistics */
  hashtable->stats.pool_realloc_count++;

  /* change capacity now */
  hashtable->pool.capacity = capacity;

  /* realloc */
  hashtable->pool.buffer = realloc(hashtable->pool.buffer,
    hashtable->pool.capacity);
  if (hashtable->pool.buffer == NULL) {
    coucal_crit(hashtable,
      "** hashtable string pool allocation error: could not allocate "
      "%"UINT_64_FORMAT" bytes", 
      (uint64_t) hashtable->pool.capacity);
    coucal_assert(hashtable, ! "hashtable string pool allocation error");
  }

  /* recompute string address */
#define RECOMPUTE_STRING(S) do {                                     \
    if (S != NULL && S != the_empty_string) {                        \
      const size_t offset = (uintptr_t) (const char*) (S) - oldbase; \
      coucal_assert(hashtable, offset < hashtable->pool.capacity);  \
      S = &hashtable->pool.buffer[offset];                           \
      count++;                                                       \
    }                                                                \
} while(0)

  /* recompute string addresses */
  if ((uintptr_t) hashtable->pool.buffer != oldbase) {
    size_t i;
    for(i = 0 ; i < hash_size ; i++) {
      RECOMPUTE_STRING(hashtable->items[i].name);
    }
    for (i = 0; i < hashtable->stash.extent; i++) {
      RECOMPUTE_STRING(hashtable->stash.items[i].name);
    }
  }

#undef RECOMPUTE_STRING

  coucal_debug(hashtable, "reallocated string pool for "
                "%"UINT_64_FORMAT" strings: %"UINT_64_FORMAT" bytes",
                (uint64_t) count, (uint64_t) hashtable->pool.capacity);
}

/* is this key stored inside the string pool ? */
static INTHASH_INLINE int coucal_is_pooled(const coucal hashtable,
                                           const char *name) {
  const uintptr_t base = (uintptr_t) hashtable->pool.buffer;
  const uintptr_t addr = (uintptr_t) name;
  return hashtable->pool.buffer != NULL && addr >= base &&
         addr - base < hashtable->pool.capacity;
}

static coucal_key coucal_dup_name_internal(coucal hashtable,
                                           coucal_key_const name_) {
  const char *name = (const char *) name_;
  const size_t len = strlen(name) + 1;
  char *staged = NULL;
  char *s;

  /* the pool does not allow empty strings for safety purpose ; handhe that
    (keys are being emptied when free'd to detect duplicate free) */
  if (len == 1) {
    /* uintptr_t round-trip: this key alone is const, a cast would discard it */
    return (coucal_key) (uintptr_t) the_empty_string;
  }

  /* expand pool capacity */
  coucal_assert(hashtable, hashtable->pool.size <= hashtable->pool.capacity);
  if (hashtable->pool.capacity - hashtable->pool.size < len) {
    size_t capacity;

    /* growing the pool may relocate or free the block `name` points into */
    if (coucal_is_pooled(hashtable, name)) {
      staged = (char *) malloc(len);
      if (staged == NULL) {
        coucal_crit(hashtable,
                    "** hashtable key staging error: could not allocate "
                    "%" UINT_64_FORMAT " bytes",
                    (uint64_t) len);
        coucal_assert(hashtable, !"hashtable key staging error");
      }
      memcpy(staged, name, len);
      name = staged;
    }

    for(capacity = MIN_POOL_CAPACITY ; capacity < hashtable->pool.size + len
      ; capacity <<= 1) ;
    coucal_assert(hashtable, hashtable->pool.size < capacity);
    coucal_realloc_pool(hashtable, capacity);
  }

  /* copy */
  coucal_assert(hashtable, len + hashtable->pool.size <= hashtable->pool.capacity);
  s = &hashtable->pool.buffer[hashtable->pool.size];
  memcpy(s, name, len);
  hashtable->pool.size += len;
  hashtable->pool.used += len;

  if (staged != NULL) {
    free(staged);
  }

  return s;
}

/* duplicate a key. default is to use the internal pool. */
static INTHASH_INLINE coucal_key coucal_dup_name(coucal hashtable,
                                                 coucal_key_const name) {
  return hashtable->custom.key.dup == NULL
    ? coucal_dup_name_internal(hashtable, name)
    : hashtable->custom.key.dup(hashtable->custom.key.arg, name);
}

/* internal pool free handler.
   note: pointer must have been kicked from the pool first */
static void coucal_free_key_internal(coucal hashtable, coucal_key name_) {
  char *const name = (char*) name_;
  const size_t len = strlen(name) + 1;

  /* see coucal_dup_name_internal() handling */
  if (len == 1 && name == the_empty_string) {
    return ;
  }

  coucal_assert(hashtable, *name != '\0' || !"duplicate or bad string pool release");
  hashtable->pool.used -= len;
  *name = '\0'; /* the string is now invalidated */

  /* compact the pool is too many holes  */
  if (hashtable->pool.used != 0
      && hashtable->pool.used < hashtable->pool.size / 2) {
    size_t capacity = hashtable->pool.capacity;
    /* compact and shrink */
    if (hashtable->pool.used < capacity / 4) {
      capacity /= 2;
    }
    coucal_assert(hashtable, hashtable->pool.used < capacity);
    coucal_compact_pool(hashtable, capacity);
  }
}

/* free a key. default is to use the internal pool.
   note: pointer must have been kicked from the pool first */
static void coucal_free_key(coucal hashtable, coucal_key name) {
  if (hashtable->custom.key.free == NULL) {
    coucal_free_key_internal(hashtable, name);
  } else {
    hashtable->custom.key.free(hashtable->custom.key.arg, name);
  }
}

static INTHASH_INLINE size_t coucal_hash_to_pos_(size_t lg_size,
                                                 coucal_hashkey hash) {
  /* Both casts are lossless: see coucal_is_acceptable_pow2(). */
  const coucal_hashkey mask = (coucal_hashkey) (POW2(lg_size) - 1);
  return (size_t) (hash & mask);
}

static INTHASH_INLINE size_t coucal_hash_to_pos(const coucal hashtable,
                                                coucal_hashkey hash) {
  return coucal_hash_to_pos_(hashtable->lg_size, hash);
}

int coucal_read_pvoid(coucal hashtable, coucal_key_const name, void **pvalue) {
  coucal_value value = INTHASH_VALUE_NULL;
  const int ret =
    coucal_read_value(hashtable, name, (pvalue != NULL) ? &value : NULL);
  if (pvalue != NULL)
    *pvalue = value.ptr;
  return ret;
}

void* coucal_get_pvoid(coucal hashtable, coucal_key_const name) {
  void *value;
  if (!coucal_read_pvoid(hashtable, name, &value)) {
    return NULL;
  }
  return value;
}

int coucal_write_pvoid(coucal hashtable, coucal_key_const name, void *pvalue) {
  coucal_value value = INTHASH_VALUE_NULL;

  value.ptr = pvalue;
  return coucal_write_value(hashtable, name, value);
}

void coucal_add_pvoid(coucal hashtable, coucal_key_const name, void *pvalue) {
  coucal_value value = INTHASH_VALUE_NULL;

  value.ptr = pvalue;
  coucal_write_value(hashtable, name, value);
}

int coucal_write(coucal hashtable, coucal_key_const name, intptr_t intvalue) {
  coucal_value value = INTHASH_VALUE_NULL;

  value.intg = intvalue;
  return coucal_write_value(hashtable, name, value);
}

static void coucal_default_free_handler(coucal_opaque arg,
                                        coucal_value value) {
  (void) arg;
  if (value.ptr != NULL)
    free(value.ptr);
}

static INTHASH_INLINE void coucal_del_value_(coucal hashtable, coucal_value *pvalue) {
  if (pvalue->ptr != NULL) {
    if (hashtable->custom.value.free != NULL)
      hashtable->custom.value.free(hashtable->custom.value.arg, *pvalue);
    pvalue->ptr = NULL;
  }
}

static INTHASH_INLINE void coucal_del_value(coucal hashtable, size_t pos) {
  coucal_del_value_(hashtable, &hashtable->items[pos].value);
}

static void coucal_del_name(coucal hashtable, coucal_item *item) {
  const coucal_hashkeys nullHash = INTHASH_KEYS_NULL;
  char *const name = (char*) item->name;
  item->name = NULL;  /* there must be no reference remaining */
  item->hashes = nullHash;
  /* free after detach (we may compact the pool) */
  coucal_free_key(hashtable, name);
}

static void coucal_del_item(coucal hashtable, coucal_item *pitem) {
  coucal_del_value_(hashtable, &pitem->value);
  coucal_del_name(hashtable, pitem);
}

static int coucal_add_item_(coucal hashtable, coucal_item item);
static void coucal_drain_stash(coucal hashtable);

/* Double the stash: keys sharing both hashes have nowhere else to go. */
static void coucal_expand_stash(coucal hashtable) {
  const size_t prev_capacity = hashtable->stash.capacity;
  const size_t capacity = prev_capacity != 0 ? prev_capacity * 2 : STASH_SIZE;
  const size_t alloc_size = capacity * sizeof(coucal_item);

  /* the byte count must not wrap, or the block would be too small */
  coucal_assert(hashtable,
                prev_capacity <= ((size_t) -1) / (2 * sizeof(coucal_item)));
  hashtable->stash.items =
      (coucal_item *) realloc(hashtable->stash.items, alloc_size);
  if (hashtable->stash.items == NULL) {
    coucal_crit(hashtable,
                "** hashtable stash allocation error: could not allocate "
                "%" UINT_64_FORMAT " bytes",
                (uint64_t) alloc_size);
    coucal_assert(hashtable, !"hashtable stash allocation error");
  }
  hashtable->stash.capacity = capacity;

  /* past the first block, the keys were likely chosen to collide */
  if (prev_capacity != 0) {
    coucal_warning(hashtable,
                   "stash expanded to %" UINT_64_FORMAT " entries with "
                   "%" UINT_64_FORMAT " elements used out of "
                   "%" UINT_64_FORMAT,
                   (uint64_t) capacity, (uint64_t) hashtable->used,
                   (uint64_t) POW2(hashtable->lg_size));
  }
}

/* Write (add or replace) a value in the hashtable. */
static int coucal_write_value_(coucal hashtable, coucal_key_const name,
                               coucal_value value) {
  coucal_item item;
  size_t pos;
  const coucal_hashkeys hashes = coucal_calc_hashes(hashtable, name);

  /* Statistics */
  hashtable->stats.write_count++;

  /* replace at position 1 ? */
  pos = coucal_hash_to_pos(hashtable, hashes.hash1);
  if (coucal_matches(hashtable, pos, name, &hashes)) {
    coucal_del_value(hashtable, pos);
    hashtable->items[pos].value = value;
    return 0;  /* replaced */
  }

  /* replace at position 2 ? */
  pos = coucal_hash_to_pos(hashtable, hashes.hash2);
  if (coucal_matches(hashtable, pos, name, &hashes)) {
    coucal_del_value(hashtable, pos);
    hashtable->items[pos].value = value;
    return 0;  /* replaced */
  }

  /* replace in the stash ? */
  if (hashtable->stash.size != 0) {
    size_t i;
    for (i = 0; i < hashtable->stash.extent; i++) {
      if (coucal_matches_(hashtable, &hashtable->stash.items[i], name, 
                           &hashes)) {
        coucal_del_value_(hashtable, &hashtable->stash.items[i].value);
        hashtable->stash.items[i].value = value;
        return 0;  /* replaced */
      }
    }
  }

  /* Statistics */
  hashtable->stats.add_count++;

  /* the write turned out to be an add: reshuffling is allowed from here on */
  if (hashtable->stash.size != 0) {
    coucal_drain_stash(hashtable);
  }

  /* otherwise we need to create a new item */
  item.name = coucal_dup_name(hashtable, name);
  item.value = value;
  item.hashes = hashes;

  return coucal_add_item_(hashtable, item);
}

/* Return the string representation of a key */
static const char* coucal_print_key(coucal hashtable,
                                    coucal_key_const name) {
  return hashtable->custom.print.key != NULL
    ? hashtable->custom.print.key(hashtable->custom.print.arg, name)
    : (const char*) name;
}

/* Add a new item in the hashtable. The item SHALL NOT be already present. */
static int coucal_add_item_(coucal hashtable, coucal_item item) {
  coucal_hashkey cuckoo_hash, initial_cuckoo_hash;
  size_t loops;
  size_t pos;

  /* place at free position 1 ? */
  pos = coucal_hash_to_pos(hashtable, item.hashes.hash1);
  if (coucal_is_free(hashtable, pos)) {
    hashtable->items[pos] = item;
    return 1; /* added */
  } else {
    /* place at free position 2 ? */
    pos = coucal_hash_to_pos(hashtable, item.hashes.hash2);
    if (coucal_is_free(hashtable, pos)) {
      hashtable->items[pos] = item;
      return 1; /* added */
    }
    /* prepare cuckoo ; let's take position 1 */
    else {
      cuckoo_hash = initial_cuckoo_hash = item.hashes.hash1;
      coucal_trace(hashtable,
                    "debug:collision with '%s' at %"UINT_64_FORMAT
                    " (%"UINT_64_HEX_FORMAT")",
                     coucal_print_key(hashtable, item.name),
                     (uint64_t) pos, (uint64_t) cuckoo_hash);
    }
  }

  /* put 'item' in place with hash 'cuckoo_hash' */
  for(loops = POW2(hashtable->lg_size) ; loops != 0 ; --loops) {
    const size_t pos = coucal_hash_to_pos(hashtable, cuckoo_hash);

    coucal_trace(hashtable,
                  "\tdebug:placing cuckoo '%s' at %"UINT_64_FORMAT
                  " (%"UINT_64_HEX_FORMAT")",
                  coucal_print_key(hashtable, item.name),
                  (uint64_t) pos, (uint64_t) cuckoo_hash);

    /* place at alternate free position ? */
    if (coucal_is_free(hashtable, pos)) {
      coucal_trace(hashtable, "debug:free position");
      hashtable->items[pos] = item;
      return 1; /* added */
    }
    /* then cuckoo's place it is */
    else {
      /* replace */
      const coucal_item backup_item = hashtable->items[pos];
      hashtable->items[pos] = item;

      /* statistics */
      hashtable->stats.cuckoo_moved++;

      /* take care of new lost item */
      item = backup_item;

      /* we just kicked this item from its position 1 */
      if (pos == coucal_hash_to_pos(hashtable, item.hashes.hash1)) {
        /* then place it on position 2 on next run */
        coucal_trace(hashtable, "\tdebug:position 1");
        cuckoo_hash = item.hashes.hash2;
      }
      /* we just kicked this item from its position 2 */
      else if (pos == coucal_hash_to_pos(hashtable, item.hashes.hash2)) {
        /* then place it on position 1 on next run */
        coucal_trace(hashtable, "\tdebug:position 2");
        cuckoo_hash = item.hashes.hash1;
      }
      else {
        coucal_assert(hashtable, ! "hashtable internal error: unexpected position");
      }

      /* we are looping (back to same hash) */
      /* TODO FIXME: we should actually check the positions */
      if (cuckoo_hash == initial_cuckoo_hash) {
        /* emergency stash */
        break;
      }
    }
  }

  /* emergency stashing for the rare cases of collisions */
  {
    size_t i;
    for (i = 0;
         i < hashtable->stash.extent && hashtable->stash.items[i].name != NULL;
         i++)
      ;
    if (i == hashtable->stash.extent) {
      if (i == hashtable->stash.capacity) {
        coucal_expand_stash(hashtable);
      }
      hashtable->stash.extent++;
    }
    hashtable->stash.items[i] = item;
    hashtable->stash.size++;
    /* for statistics */
    hashtable->stats.stash_added++;
    if (hashtable->stash.size > hashtable->stats.max_stash_size) {
      hashtable->stats.max_stash_size = hashtable->stash.size;
    }
    coucal_debug(hashtable, "used stash because of collision (%d entries)",
                  (int) hashtable->stash.size);
    return 1; /* added */
  }
}

static INTHASH_INLINE int coucal_is_acceptable_pow2(size_t lg_size) {
  return lg_size <= COUCAL_HASH_SIZE && lg_size < sizeof(size_t)*8;
}

/* Never called on delete: that would move a stashed item backwards past a
   running enumeration. */
static void coucal_drain_stash(coucal hashtable) {
  size_t i;

  for (i = 0; i < hashtable->stash.extent; i++) {
    coucal_item *const item = &hashtable->stash.items[i];
    if (item->name != NULL) {
      const size_t pos1 = coucal_hash_to_pos(hashtable, item->hashes.hash1);
      const size_t pos2 = coucal_hash_to_pos(hashtable, item->hashes.hash2);
      const size_t pos =
          coucal_is_free(hashtable, pos1)
              ? pos1
              : (coucal_is_free(hashtable, pos2) ? pos2 : (size_t) -1);
      if (pos != (size_t) -1) {
        hashtable->items[pos] = *item;
        memset(item, 0, sizeof(*item));
        hashtable->stash.size--;
        coucal_debug(hashtable, "debug:moved item from stash (%d entries)",
                     (int) hashtable->stash.size);
      }
    }
  }
  while (hashtable->stash.extent != 0 &&
         hashtable->stash.items[hashtable->stash.extent - 1].name == NULL) {
    hashtable->stash.extent--;
  }
}

int coucal_write_value(coucal hashtable, coucal_key_const name,
                       coucal_value_const value) {
  /* replace of add item */
  const int ret = coucal_write_value_(hashtable, name, value);

  /* added ? */
  if (ret) {
    /* size of half of the table */
    const size_t half_size = POW2(hashtable->lg_size - 1);

    /* size of half of the stash */
    const size_t half_stash_size = STASH_SIZE / 2;

    /* item was added: increase count */
    hashtable->used++;

    /* table half full, or stash half full and table 1/8 full: keys sharing
       both hashes never leave the stash, and must not double the table at
       every add */
    if (hashtable->used >= half_size ||
        (hashtable->stash.size >= half_stash_size &&
         hashtable->used >= half_size / 4)) {
      size_t i;

      /* size before  */
      const size_t prev_power = hashtable->lg_size;
      const size_t prev_size = half_size * 2;
      const size_t prev_alloc_size = prev_size*sizeof(coucal_item);

      /* size after doubling it ; a wrap here would silently under-allocate */
      const int size_overflow =
          prev_size > ((size_t) -1) / (2 * sizeof(coucal_item));
      const size_t alloc_size = size_overflow ? 0 : prev_alloc_size * 2;

      /* statistics */
      hashtable->stats.rehash_count++;

      /* realloc */
      hashtable->lg_size++;
      coucal_assert(hashtable, coucal_is_acceptable_pow2(hashtable->lg_size));
      coucal_assert(hashtable, !size_overflow);
      hashtable->items = 
        (coucal_item *) realloc(hashtable->items, alloc_size);
      if (hashtable->items == NULL) {
        coucal_crit(hashtable,
          "** hashtable allocation error: "
          "could not allocate %"UINT_64_FORMAT" bytes", 
          (uint64_t) alloc_size);
        coucal_assert(hashtable, ! "hashtable allocation error");
      }

      /* clear upper half */
      memset(&hashtable->items[prev_size], 0, prev_alloc_size);

      /* relocate lower half items when needed */
      for(i = 0 ; i < prev_size ; i++) {
        if (!coucal_is_free(hashtable, i)) {
          const coucal_hashkeys *const hashes = &hashtable->items[i].hashes;

          /* currently at old position 1 */
          if (coucal_hash_to_pos_(prev_power, hashes->hash1) == i) {
            const size_t pos = coucal_hash_to_pos(hashtable, hashes->hash1);
            /* no more the expected position */
            if (pos != i) {
              coucal_assert(hashtable, pos >= prev_size);
              hashtable->items[pos] = hashtable->items[i];
              memset(&hashtable->items[i], 0, sizeof(hashtable->items[i]));
            }
          }
          else if (coucal_hash_to_pos_(prev_power, hashes->hash2) == i) {
            const size_t pos = coucal_hash_to_pos(hashtable, hashes->hash2);
            /* no more the expected position */
            if (pos != i) {
              coucal_assert(hashtable, pos >= prev_size);
              hashtable->items[pos] = hashtable->items[i];
              memset(&hashtable->items[i], 0, sizeof(hashtable->items[i]));
            }
          }
          else {
            coucal_assert(hashtable, ! "hashtable unexpected internal error (bad position)");
          }
        }
      }

      coucal_debug(hashtable,
                    "expanded hashtable to %"UINT_64_FORMAT" elements",
                    (uint64_t) POW2(hashtable->lg_size));

      /* attempt to merge the stash if present */
      if (hashtable->stash.size != 0) {
        const size_t old_extent = hashtable->stash.extent;
        const size_t old_size = hashtable->stash.size;
        size_t i;

        /* re-insert in place: a re-stashed item takes the lowest hole, at or
           below the slot it left, so the stash ends up packed */
        for (i = 0; i < old_extent; i++) {
          const coucal_item item = hashtable->stash.items[i];
          if (item.name != NULL) {
            memset(&hashtable->stash.items[i], 0, sizeof(item));
            hashtable->stash.size--;
            if (coucal_add_item_(hashtable, item) == 0) {
              coucal_assert(hashtable,
                            !"hashtable duplicate key when merging the stash");
            }
          }
        }
        hashtable->stash.extent = hashtable->stash.size;

        /* logging */
        coucal_assert(hashtable, hashtable->stash.size <= old_size);
        if (hashtable->stash.size < old_size) {
          coucal_debug(hashtable, "reduced stash size from %"UINT_64_FORMAT" "
                        "to %"UINT_64_FORMAT,
                        (uint64_t) old_size, (uint64_t) hashtable->stash.size);
        } else {
          coucal_trace(hashtable, "stash has still %"UINT_64_FORMAT" elements",
                        (uint64_t) hashtable->stash.size);
        }
      }
    }
  }

  return ret;
}

void coucal_add(coucal hashtable, coucal_key_const name, intptr_t intvalue) {
  coucal_value value = INTHASH_VALUE_NULL;

  memset(&value, 0, sizeof(value));
  value.intg = intvalue;
  coucal_write_value(hashtable, name, value);
}

int coucal_read(coucal hashtable, coucal_key_const name, intptr_t * intvalue) {
  coucal_value value = INTHASH_VALUE_NULL;
  int ret =
    coucal_read_value(hashtable, name, (intvalue != NULL) ? &value : NULL);
  if (intvalue != NULL)
    *intvalue = value.intg;
  return ret;
}

coucal_value* coucal_fetch_value_hashes(coucal hashtable,
                                        coucal_key_const name,
                                        const coucal_hashkeys *hashes) {
  size_t pos;

  /* found at position 1 ? */
  pos = coucal_hash_to_pos(hashtable, hashes->hash1);
  if (coucal_matches(hashtable, pos, name, hashes)) {
    return &hashtable->items[pos].value;
  }

  /* found at position 2 ? */
  pos = coucal_hash_to_pos(hashtable, hashes->hash2);
  if (coucal_matches(hashtable, pos, name, hashes)) {
    return &hashtable->items[pos].value;
  }

  /* find in stash ? */
  if (hashtable->stash.size != 0) {
    size_t i;
    for (i = 0; i < hashtable->stash.extent; i++) {
      if (coucal_matches_(hashtable, &hashtable->stash.items[i], name,
                          hashes)) {
        return &hashtable->stash.items[i].value;
      }
    }
  }

  /* not found */
  return NULL;
}

INTHASH_INLINE coucal_value* coucal_fetch_value(coucal hashtable,
                                                coucal_key_const name) {
  const coucal_hashkeys hashes = coucal_calc_hashes(hashtable, name);
  return coucal_fetch_value_hashes(hashtable, name, &hashes);
}

int coucal_read_value(coucal hashtable, coucal_key_const name,
                      coucal_value * pvalue) {
  coucal_value* const value = coucal_fetch_value(hashtable, name);
  if (value != NULL) {
    if (pvalue != NULL) {
      *pvalue = *value;
    }
    return 1;
  }
  return 0;
}

static size_t coucal_inc_(coucal hashtable, coucal_key_const name,
                          size_t inc) {
  coucal_value* const value = coucal_fetch_value(hashtable, name);
  if (value != NULL) {
    value->uintg += inc;
    return value->uintg;
  } else {
    /* create a new value */
    const int ret = coucal_write(hashtable, name, inc);
    coucal_assert(hashtable, ret);
    return inc;
  }
}

int coucal_inc(coucal hashtable, coucal_key_const name) {
  return (int) coucal_inc_(hashtable, name, 1);
}

int coucal_dec(coucal hashtable, coucal_key_const name) {
  return (int) coucal_inc_(hashtable, name, (size_t) -1);
}

int coucal_exists(coucal hashtable, coucal_key_const name) {
  return coucal_read_value(hashtable, name, NULL);
}

static int coucal_remove_(coucal hashtable, coucal_key_const name,
                          const coucal_hashkeys *hashes) {
  size_t pos;

  /* found at position 1 ? */
  pos = coucal_hash_to_pos(hashtable, hashes->hash1);
  if (coucal_matches(hashtable, pos, name, hashes)) {
    coucal_del_item(hashtable, &hashtable->items[pos]);
    return 1;
  }

  /* found at position 2 ? */
  pos = coucal_hash_to_pos(hashtable, hashes->hash2);
  if (coucal_matches(hashtable, pos, name, hashes)) {
    coucal_del_item(hashtable, &hashtable->items[pos]);
    return 1;
  }

  /* find in stash ? */
  if (hashtable->stash.size != 0) {
    size_t i;
    for (i = 0; i < hashtable->stash.extent; i++) {
      if (coucal_matches_(hashtable, &hashtable->stash.items[i], name,
                           hashes)) {
        /* leave a hole: compacting would shift entries backwards past a
           running enumeration's cursor */
        coucal_del_item(hashtable, &hashtable->stash.items[i]);
        hashtable->stash.size--;
        while (hashtable->stash.extent != 0 &&
               hashtable->stash.items[hashtable->stash.extent - 1].name ==
                   NULL) {
          hashtable->stash.extent--;
        }
        coucal_debug(hashtable, "debug:deleted item in stash (%d entries)",
          (int) hashtable->stash.size);
        return 1;
      }
    }
  }

  /* not found */
  return 0;
}

int coucal_remove(coucal hashtable, coucal_key_const name) {
  const coucal_hashkeys hashes = coucal_calc_hashes(hashtable, name);
  const int ret = coucal_remove_(hashtable, name, &hashes);

  if (ret) {
    /* item was removed: decrease count */
    coucal_assert(hashtable, hashtable->used != 0);
    hashtable->used--;
  }

  return ret;
}

int coucal_readptr(coucal hashtable, coucal_key_const name, intptr_t * value) {
  intptr_t discarded;
  intptr_t *const dest = (value != NULL) ? value : &discarded;
  int ret;

  *dest = 0;
  ret = coucal_read(hashtable, name, dest);
  if (*dest == 0)
    ret = 0;
  return ret;
}

intptr_t coucal_get_intptr(coucal hashtable, coucal_key_const name) {
  intptr_t value;
  if (!coucal_read(hashtable, name, &value)) {
    return 0;
  }
  return value;
}

static INTHASH_INLINE size_t coucal_get_pow2(size_t initial_size) {
  size_t size;
  /* short-circuit: POW2() must never shift by the width of size_t */
  for (size = MIN_LG_SIZE;
       coucal_is_acceptable_pow2(size) && POW2(size) < initial_size; size++)
    ;
  return size;
}

coucal coucal_new(size_t initial_size) {
  const size_t lg_size = coucal_get_pow2(initial_size);
  coucal hashtable;
  coucal_item *items;

  if (!coucal_is_acceptable_pow2(lg_size)) {
    return NULL;
  }

  hashtable = (coucal) calloc(1, sizeof(struct_coucal));
  items = (coucal_item *) calloc(POW2(lg_size), sizeof(coucal_item));

  if (items != NULL && hashtable != NULL) {
    hashtable->lg_size = lg_size;
    hashtable->items = items;
    hashtable->used = 0;
    hashtable->stash.items = NULL;
    hashtable->stash.capacity = 0;
    hashtable->stash.extent = 0;
    hashtable->stash.size = 0;
    hashtable->pool.buffer = NULL;
    hashtable->pool.size = 0;
    hashtable->pool.capacity = 0;
    hashtable->pool.used = 0;
    hashtable->stats.max_stash_size = 0;
    hashtable->stats.write_count = 0;
    hashtable->stats.add_count = 0;
    hashtable->stats.cuckoo_moved = 0;
    hashtable->stats.stash_added= 0;
    hashtable->stats.pool_compact_count = 0;
    hashtable->stats.pool_realloc_count = 0;
    hashtable->stats.rehash_count = 0;
    hashtable->custom.value.free = NULL;
    hashtable->custom.value.arg = NULL;
    hashtable->custom.key.dup = NULL;
    hashtable->custom.key.free = NULL;
    hashtable->custom.key.hash = NULL;
    hashtable->custom.key.equals = NULL;
    hashtable->custom.key.arg = NULL;
    hashtable->custom.error.log = NULL;
    hashtable->custom.error.fatal = NULL;
    hashtable->custom.error.name = NULL;
    hashtable->custom.error.arg = NULL;
    hashtable->custom.print.key = NULL;
    hashtable->custom.print.value = NULL;
    hashtable->custom.print.arg = NULL;
    return hashtable;
  }
  if (items != NULL) {
    free(items);
  }
  if (hashtable != NULL) {
    free(hashtable);
  }
  return NULL;
}

int coucal_created(coucal hashtable) {
  return hashtable != NULL && hashtable->items != NULL;
}

void coucal_value_is_malloc(coucal hashtable, int flag) {
  if (flag) {
    if (hashtable->custom.value.free == NULL) {
      hashtable->custom.value.free = coucal_default_free_handler;
      hashtable->custom.value.arg = NULL;
    }
  } else {
    hashtable->custom.value.free = NULL;
    hashtable->custom.value.arg = NULL;
  }
}

void coucal_set_name(coucal hashtable, coucal_key_const name) {
  hashtable->custom.error.name = name;
}

void coucal_value_set_value_handler(coucal hashtable,
                                    t_coucal_value_freehandler free,
                                    coucal_opaque arg) {
  hashtable->custom.value.free = free;
  hashtable->custom.value.arg = arg;
}

void coucal_value_set_key_handler(coucal hashtable,
                                  t_coucal_duphandler dup,
                                  t_coucal_key_freehandler free,
                                  t_coucal_hasheshandler hash,
                                  t_coucal_cmphandler equals,
                                  coucal_opaque arg) {
  /* dup and free must be consistent */
  coucal_assert(hashtable, ( dup == NULL ) == ( free == NULL ) );
  hashtable->custom.key.dup = dup;
  hashtable->custom.key.free = free;
  hashtable->custom.key.hash = hash;
  hashtable->custom.key.equals = equals;
  hashtable->custom.key.arg = arg;
}

void coucal_set_assert_handler(coucal hashtable,
                               t_coucal_loghandler log,
                               t_coucal_asserthandler fatal,
                               coucal_opaque arg) {
  hashtable->custom.error.log = log;
  hashtable->custom.error.fatal = fatal;
  hashtable->custom.error.arg = arg;
}

void coucal_set_print_handler(coucal hashtable,
                              t_coucal_printkeyhandler key,
                              t_coucal_printvaluehandler value,
                              coucal_opaque arg) {
  hashtable->custom.print.key = key;
  hashtable->custom.print.value = value;
  hashtable->custom.print.arg = arg;
}

size_t coucal_nitems(coucal hashtable) {
  if (hashtable != NULL)
    return hashtable->used;
  return 0;
}

size_t coucal_memory_size(coucal hashtable) {
  const size_t size_struct = sizeof(struct_coucal);
  const size_t hash_size = POW2(hashtable->lg_size)*sizeof(coucal_item);
  const size_t pool_size = hashtable->pool.capacity*sizeof(char);
  const size_t stash_size = hashtable->stash.capacity * sizeof(coucal_item);
  return size_struct + hash_size + pool_size + stash_size;
}

size_t coucal_hash_size(void) {
  return COUCAL_HASH_SIZE;
}

void coucal_delete(coucal *phashtable) {
  if (phashtable != NULL) {
    coucal hashtable = *phashtable;
    if (hashtable != NULL) {
      coucal_log_stats(hashtable);
      if (hashtable->items != NULL) {
        /* we need to delete values */
        const size_t hash_size = POW2(hashtable->lg_size);
        /* internal-pool names go away with the pool buffer below */
        const int free_names = hashtable->custom.key.free != NULL;
        size_t i;

        /* wipe hashtable values (and names, if custom-allocated) */
        for(i = 0 ; i < hash_size ; i++) {
          if (!coucal_is_free(hashtable, i)) {
            coucal_del_value(hashtable, i);
            if (free_names) {
              coucal_del_name(hashtable, &hashtable->items[i]);
            }
          }
        }

        /* wipe stash values (and names); holes below extent are not live */
        for (i = 0; i < hashtable->stash.extent; i++) {
          coucal_item *const item = &hashtable->stash.items[i];
          if (item->name != NULL) {
            coucal_del_value_(hashtable, &item->value);
            if (free_names) {
              coucal_del_name(hashtable, item);
            }
          }
        }
      }
      /* wipe top-level */
      hashtable->lg_size = 0;
      hashtable->used = 0;
      free(hashtable->pool.buffer);
      hashtable->pool.buffer = NULL;
      free(hashtable->items);
      hashtable->items = NULL;
      free(hashtable->stash.items);
      hashtable->stash.items = NULL;
      free(hashtable);
      *phashtable = NULL;
    }
  }
}

/* Enumerator */

struct_coucal_enum coucal_enum_new(coucal hashtable) {
  struct_coucal_enum e;

  e.index = 0;
  e.table = hashtable;
  return e;
}

coucal_item *coucal_enum_next(struct_coucal_enum * e) {
  const size_t hash_size = POW2(e->table->lg_size);
  for( ; e->index < hash_size 
    && coucal_is_free(e->table, e->index) ; e->index++) ;
  /* enumerate all table */
  if (e->index < hash_size) {
    coucal_item *const next = &e->table->items[e->index];
    e->index++;
    return next;
  }
  /* enumerate stash if present */
  for (; e->index < hash_size + e->table->stash.extent &&
         e->table->stash.items[e->index - hash_size].name == NULL;
       e->index++)
    ;
  if (e->index < hash_size + e->table->stash.extent) {
    coucal_item *const next = &e->table->stash.items[e->index - hash_size];
    e->index++;
    return next;
  }
  /* eof */
  return NULL;
}

void coucal_set_global_assert_handler(t_coucal_loghandler log,
                                      t_coucal_asserthandler fatal) {
  global_log_handler = log;
  global_assert_handler = fatal;
}
