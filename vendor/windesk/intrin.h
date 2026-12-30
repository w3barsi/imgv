// Minimal stand-in for clang's <intrin.h>. Blood's C pre-scan refuses the __asm__ blocks in
// clang's header, and the Windows SDK headers we pull in only need these few helpers.
#ifndef IMGV_WINDESK_INTRIN_SHADOW_H
#define IMGV_WINDESK_INTRIN_SHADOW_H

typedef struct { long long q[2]; } __m128i;
typedef struct { long long q[4]; } __m256i;

static inline __m128i _mm_loadu_si128(const void *p) {
    __m128i r;
    const unsigned char *s = (const unsigned char *)p;
    for (int i = 0; i < 16; i++) ((unsigned char *)&r)[i] = s[i];
    return r;
}
static inline __m128i _mm_loadu_si64(const void *p) {
    __m128i r;
    const unsigned char *s = (const unsigned char *)p;
    for (int i = 0; i < 16; i++) ((unsigned char *)&r)[i] = i < 8 ? s[i] : 0;
    return r;
}
static inline __m128i _mm_cvtsi32_si128(int v) {
    __m128i r;
    for (int i = 0; i < 16; i++) ((unsigned char *)&r)[i] = 0;
    *(int *)&r = v;
    return r;
}
static inline __m128i _mm_set1_epi16(short c) {
    __m128i r;
    for (int i = 0; i < 8; i++) ((short *)&r)[i] = c;
    return r;
}
static inline __m128i _mm_cmpeq_epi16(__m128i a, __m128i b) {
    __m128i r;
    for (int i = 0; i < 8; i++)
        ((short *)&r)[i] = ((short *)&a)[i] == ((short *)&b)[i] ? (short)-1 : (short)0;
    return r;
}
static inline int _mm_movemask_epi8(__m128i a) {
    int m = 0;
    for (int i = 0; i < 16; i++)
        if (((unsigned char *)&a)[i] & 0x80) m |= 1 << i;
    return m;
}
static inline __m256i _mm256_broadcastw_epi16(__m128i a) {
    __m256i r;
    short c = *(short *)&a;
    for (int i = 0; i < 16; i++) ((short *)&r)[i] = c;
    return r;
}
static inline __m256i _mm256_loadu_si256(const void *p) {
    __m256i r;
    const unsigned char *s = (const unsigned char *)p;
    for (int i = 0; i < 32; i++) ((unsigned char *)&r)[i] = s[i];
    return r;
}
static inline __m256i _mm256_cmpeq_epi16(__m256i a, __m256i b) {
    __m256i r;
    for (int i = 0; i < 16; i++)
        ((short *)&r)[i] = ((short *)&a)[i] == ((short *)&b)[i] ? (short)-1 : (short)0;
    return r;
}
static inline int _mm256_movemask_epi8(__m256i a) {
    unsigned int m = 0;
    for (int i = 0; i < 32; i++)
        if (((unsigned char *)&a)[i] & 0x80) m |= 1u << i;
    return (int)m;
}

unsigned char _BitScanForward(unsigned long *index, unsigned long mask);
unsigned char _BitScanForward64(unsigned long *index, unsigned long long mask);
unsigned char _BitScanReverse(unsigned long *index, unsigned long mask);
unsigned char _BitScanReverse64(unsigned long *index, unsigned long long mask);
unsigned int _rotl(unsigned int v, int s);
unsigned int _rotr(unsigned int v, int s);
unsigned long long _rotl64(unsigned long long v, int s);
unsigned long long _rotr64(unsigned long long v, int s);
unsigned long long __popcnt64(unsigned long long v);
void __cpuid(int info[4], int leaf);
void __cpuidex(int info[4], int leaf, int subleaf);
static inline void __debugbreak(void) { }

#endif
