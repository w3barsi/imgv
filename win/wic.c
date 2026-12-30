// Windows Imaging Component (WIC) fallback decoder for imgv.
// Used for formats pkg/image does not decode: AVIF, HEIC/HEIF, ICO/CUR (and any other
// container a WIC codec is installed for on the machine). Output is straight RGBA8.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Same cap as the viewer's raster cap (256 MiB RGBA). Kept in sync with viewer MAX_PIXELS.
#define IMGV_WIC_MAX_PIXELS 67108864ULL

// Return codes shared with wic.blood.
#define IMGV_WIC_OK 0
#define IMGV_WIC_TOO_SMALL 1
#define IMGV_WIC_DECODE_ERROR 2
#define IMGV_WIC_UNSUPPORTED 3
#define IMGV_WIC_TOO_LARGE 4
#define IMGV_WIC_NO_MEMORY 5

static int imgv_wic_select_frame(IWICBitmapDecoder *decoder, IWICBitmapFrameDecode **out_frame, uint32_t *out_w, uint32_t *out_h) {
    UINT count = 0;
    if (FAILED(IWICBitmapDecoder_GetFrameCount(decoder, &count)) || count == 0u) return IMGV_WIC_DECODE_ERROR;
    IWICBitmapFrameDecode *best = NULL;
    uint32_t best_w = 0u, best_h = 0u;
    uint64_t best_area = 0u;
    for (UINT i = 0u; i < count; i++) {
        IWICBitmapFrameDecode *frame = NULL;
        if (FAILED(IWICBitmapDecoder_GetFrame(decoder, i, &frame)) || !frame) continue;
        UINT w = 0u, h = 0u;
        if (FAILED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) || w == 0u || h == 0u) {
            IWICBitmapFrameDecode_Release(frame);
            continue;
        }
        uint64_t area = (uint64_t)w * (uint64_t)h;
        if (!best || area > best_area) {
            if (best) IWICBitmapFrameDecode_Release(best);
            best = frame;
            best_w = (uint32_t)w;
            best_h = (uint32_t)h;
            best_area = area;
        } else {
            IWICBitmapFrameDecode_Release(frame);
        }
    }
    if (!best) return IMGV_WIC_DECODE_ERROR;
    *out_frame = best;
    *out_w = best_w;
    *out_h = best_h;
    return IMGV_WIC_OK;
}

// Decodes the largest frame of `data` through WIC into `rgba` (straight RGBA8, row-major).
// Returns IMGV_WIC_OK, or IMGV_WIC_TOO_SMALL with *out_w/*out_h set when `rgba` is NULL (size
// probe, regardless of the pixel cap) or too small; IMGV_WIC_TOO_LARGE when `rgba` is non-NULL
// and the frame exceeds IMGV_WIC_MAX_PIXELS.
int imgv_wic_decode(const uint8_t *data, size_t data_len, uint8_t *rgba, size_t rgba_len, uint32_t *out_w, uint32_t *out_h) {
    if (!data || data_len == 0u || !out_w || !out_h) return IMGV_WIC_DECODE_ERROR;
    if (data_len > 0xFFFFFFFFu) return IMGV_WIC_UNSUPPORTED;
    *out_w = 0u;
    *out_h = 0u;

    HRESULT hr_init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int did_init = (hr_init == S_OK || hr_init == S_FALSE);
    if (FAILED(hr_init) && hr_init != RPC_E_CHANGED_MODE) return IMGV_WIC_DECODE_ERROR;

    int result = IMGV_WIC_DECODE_ERROR;
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    uint8_t *bgra = NULL;

    HRESULT hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&factory);
    if (FAILED(hr) || !factory) { result = IMGV_WIC_UNSUPPORTED; goto done; }

    hr = IWICImagingFactory_CreateStream(factory, &stream);
    if (FAILED(hr) || !stream) goto done;
    hr = IWICStream_InitializeFromMemory(stream, (BYTE *)data, (DWORD)data_len);
    if (FAILED(hr)) goto done;

    hr = IWICImagingFactory_CreateDecoderFromStream(factory, (IStream *)stream, NULL, WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || !decoder) { result = IMGV_WIC_UNSUPPORTED; goto done; }

    uint32_t w = 0u, h = 0u;
    result = imgv_wic_select_frame(decoder, &frame, &w, &h);
    if (result != IMGV_WIC_OK) goto done;
    *out_w = w;
    *out_h = h;

    if (!rgba) { result = IMGV_WIC_TOO_SMALL; goto done; }
    uint64_t pixels = (uint64_t)w * (uint64_t)h;
    if (pixels > IMGV_WIC_MAX_PIXELS) { result = IMGV_WIC_TOO_LARGE; goto done; }
    uint64_t need = pixels * 4uLL;
    if (rgba_len < need) { result = IMGV_WIC_TOO_SMALL; goto done; }

    hr = IWICImagingFactory_CreateFormatConverter(factory, &conv);
    if (FAILED(hr) || !conv) goto done;
    hr = IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) goto done;

    // Copy into our own buffer first so the alpha-preserving RGBA swizzle never sees a partial row.
    bgra = (uint8_t *)malloc((size_t)need);
    if (!bgra) { result = IMGV_WIC_NO_MEMORY; goto done; }
    UINT stride = w * 4u;
    hr = IWICFormatConverter_CopyPixels(conv, NULL, stride, (UINT)need, bgra);
    if (FAILED(hr)) goto done;

    for (uint64_t i = 0u; i < pixels; i++) {
        uint8_t b = bgra[i * 4u + 0u];
        uint8_t g = bgra[i * 4u + 1u];
        uint8_t r = bgra[i * 4u + 2u];
        uint8_t a = bgra[i * 4u + 3u];
        rgba[i * 4u + 0u] = r;
        rgba[i * 4u + 1u] = g;
        rgba[i * 4u + 2u] = b;
        rgba[i * 4u + 3u] = a;
    }
    result = IMGV_WIC_OK;

done:
    if (bgra) free(bgra);
    if (conv) IWICFormatConverter_Release(conv);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    if (did_init) CoUninitialize();
    return result;
}

// Decodes the largest frame of `data` through WIC scaled to `target_w` x `target_h` (each axis
// clamped to the native size; 0 means native) into `rgba` (straight RGBA8, row-major). The shim
// allocates no full-resolution raster: WIC streams the frame through IWICBitmapScaler.
// Returns IMGV_WIC_OK; when `rgba` is NULL (size probe) or too small, IMGV_WIC_TOO_SMALL with the
// clamped target dims in *out_w/*out_h; IMGV_WIC_TOO_LARGE when the target exceeds
// IMGV_WIC_MAX_PIXELS (checked only when `rgba` is non-NULL).
int imgv_wic_decode_scaled(const uint8_t *data, size_t data_len, uint32_t target_w, uint32_t target_h,
                           uint8_t *rgba, size_t rgba_len, uint32_t *out_w, uint32_t *out_h) {
    if (!data || data_len == 0u || !out_w || !out_h) return IMGV_WIC_DECODE_ERROR;
    if (data_len > 0xFFFFFFFFu) return IMGV_WIC_UNSUPPORTED;
    *out_w = 0u;
    *out_h = 0u;

    HRESULT hr_init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int did_init = (hr_init == S_OK || hr_init == S_FALSE);
    if (FAILED(hr_init) && hr_init != RPC_E_CHANGED_MODE) return IMGV_WIC_DECODE_ERROR;

    int result = IMGV_WIC_DECODE_ERROR;
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICFormatConverter *conv = NULL;

    HRESULT hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&factory);
    if (FAILED(hr) || !factory) { result = IMGV_WIC_UNSUPPORTED; goto done; }

    hr = IWICImagingFactory_CreateStream(factory, &stream);
    if (FAILED(hr) || !stream) goto done;
    hr = IWICStream_InitializeFromMemory(stream, (BYTE *)data, (DWORD)data_len);
    if (FAILED(hr)) goto done;

    hr = IWICImagingFactory_CreateDecoderFromStream(factory, (IStream *)stream, NULL, WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || !decoder) { result = IMGV_WIC_UNSUPPORTED; goto done; }

    uint32_t w = 0u, h = 0u;
    result = imgv_wic_select_frame(decoder, &frame, &w, &h);
    if (result != IMGV_WIC_OK) goto done;

    uint32_t tw = (target_w == 0u || target_w > w) ? w : target_w;
    uint32_t th = (target_h == 0u || target_h > h) ? h : target_h;
    if (w == 0u || h == 0u || tw == 0u || th == 0u) { result = IMGV_WIC_DECODE_ERROR; goto done; }
    *out_w = tw;
    *out_h = th;

    uint64_t pixels = (uint64_t)tw * (uint64_t)th;
    if (!rgba) { result = IMGV_WIC_TOO_SMALL; goto done; }
    if (pixels > IMGV_WIC_MAX_PIXELS) { result = IMGV_WIC_TOO_LARGE; goto done; }
    uint64_t need = pixels * 4uLL;
    if (rgba_len < need) { result = IMGV_WIC_TOO_SMALL; goto done; }

    IWICBitmapSource *src = (IWICBitmapSource *)frame;
    if (tw != w || th != h) {
        hr = IWICImagingFactory_CreateBitmapScaler(factory, &scaler);
        if (FAILED(hr) || !scaler) {
            result = hr == E_OUTOFMEMORY ? IMGV_WIC_NO_MEMORY : IMGV_WIC_DECODE_ERROR;
            goto done;
        }
        hr = IWICBitmapScaler_Initialize(scaler, (IWICBitmapSource *)frame, tw, th, WICBitmapInterpolationModeFant);
        if (FAILED(hr)) {
            result = hr == E_OUTOFMEMORY ? IMGV_WIC_NO_MEMORY : IMGV_WIC_DECODE_ERROR;
            goto done;
        }
        src = (IWICBitmapSource *)scaler;
    }

    hr = IWICImagingFactory_CreateFormatConverter(factory, &conv);
    if (FAILED(hr) || !conv) {
        result = hr == E_OUTOFMEMORY ? IMGV_WIC_NO_MEMORY : IMGV_WIC_DECODE_ERROR;
        goto done;
    }
    hr = IWICFormatConverter_Initialize(conv, src, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        result = hr == E_OUTOFMEMORY ? IMGV_WIC_NO_MEMORY : IMGV_WIC_DECODE_ERROR;
        goto done;
    }

    // WIC writes BGRA straight into the caller's buffer; the shim keeps no full-resolution
    // staging raster (WIC's scaler streams the frame), so no full-size malloc is needed here.
    hr = IWICFormatConverter_CopyPixels(conv, NULL, tw * 4u, (UINT)need, rgba);
    if (FAILED(hr)) {
        result = hr == E_OUTOFMEMORY ? IMGV_WIC_NO_MEMORY : IMGV_WIC_DECODE_ERROR;
        goto done;
    }

    // BGRA -> straight RGBA8 in place.
    for (uint64_t i = 0u; i < pixels; i++) {
        uint8_t b = rgba[i * 4u + 0u];
        uint8_t g = rgba[i * 4u + 1u];
        uint8_t r = rgba[i * 4u + 2u];
        uint8_t a = rgba[i * 4u + 3u];
        rgba[i * 4u + 0u] = r;
        rgba[i * 4u + 1u] = g;
        rgba[i * 4u + 2u] = b;
        rgba[i * 4u + 3u] = a;
    }
    result = IMGV_WIC_OK;

done:
    if (conv) IWICFormatConverter_Release(conv);
    if (scaler) IWICBitmapScaler_Release(scaler);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    if (did_init) CoUninitialize();
    return result;
}

// Size probe: returns IMGV_WIC_TOO_SMALL (with dimensions) for any decodable image, even one
// above IMGV_WIC_MAX_PIXELS, else an error.
int imgv_wic_info(const uint8_t *data, size_t data_len, uint32_t *out_w, uint32_t *out_h) {
    return imgv_wic_decode(data, data_len, NULL, 0u, out_w, out_h);
}

// ---------------------------------------------------------------------------------------------
// Color-managed CMYK JPEG decode.
//
// Adobe CMYK / YCCK JPEGs store ink amounts inverted (255 = no ink) and usually embed a press
// ICC profile (e.g. "U.S. Web Coated (SWOP) v2"). The native `image` decoder converts them with a
// naive CMYK multiply, which shifts blues and pinks well away from what color-managed viewers
// (Windows Photos: WIC + ICC) show. This path asks WIC for the native 32bppCMYK samples (full
// resolution, or DCT-scaled through IWICBitmapSourceTransform at the same 1/8..1/2 ratios as
// pkg/image), then converts them to sRGB BGRA with the embedded profile through
// IWICColorTransform; WIC's own CMYK conversion is the fallback when no usable profile exists.
// ---------------------------------------------------------------------------------------------

// Concatenated ICC_PROFILE APP2 chunks of a JPEG `data`, or NULL when absent/incomplete.
static uint8_t *imgv_wic_extract_icc(const uint8_t *d, size_t n, size_t *out_len) {
    if (!d || n < 4u) return NULL;
    size_t i = 2u;
    uint8_t *parts[256];
    size_t lens[256];
    memset(parts, 0, sizeof(parts));
    memset(lens, 0, sizeof(lens));
    unsigned total = 0u;
    unsigned steps = 0u;
    while (i + 4u <= n) {
        if (++steps > 65536u || d[i] != 0xFFu) break;
        while (i < n && d[i] == 0xFFu) i++;
        if (i >= n) break;
        uint8_t m = d[i++];
        if (m == 0xD9u || m == 0xDAu) break;
        if (m == 0xD8u || m == 0x01u || (m >= 0xD0u && m <= 0xD7u)) continue;
        if (i + 2u > n) break;
        unsigned ln = ((unsigned)d[i] << 8u) | (unsigned)d[i + 1u];
        if (ln < 2u || i + (size_t)ln > n) break;
        const uint8_t *seg = d + i + 2u;
        size_t sl = (size_t)ln - 2u;
        if (m == 0xE2u && sl > 14u && memcmp(seg, "ICC_PROFILE\0", 12u) == 0) {
            unsigned seq = seg[12];
            unsigned cnt = seg[13];
            if (seq >= 1u && seq <= 255u && cnt >= 1u && cnt <= 255u) {
                if (!parts[seq]) {
                    parts[seq] = (uint8_t *)malloc(sl - 14u);
                    if (parts[seq]) {
                        memcpy(parts[seq], seg + 14u, sl - 14u);
                        lens[seq] = sl - 14u;
                    }
                }
                if (cnt > total) total = cnt;
            }
        }
        i += (size_t)ln;
    }
    size_t sum = 0u;
    for (unsigned k = 1u; k <= total; k++) {
        if (!parts[k]) { total = 0u; break; }
        sum += lens[k];
    }
    uint8_t *icc = NULL;
    if (total > 0u && sum > 0u) {
        icc = (uint8_t *)malloc(sum);
        if (icc) {
            size_t at = 0u;
            for (unsigned k = 1u; k <= total; k++) {
                memcpy(icc + at, parts[k], lens[k]);
                at += lens[k];
            }
            *out_len = sum;
        }
    }
    for (unsigned k = 1u; k <= 255u; k++) if (parts[k]) free(parts[k]);
    return icc;
}

// `*out` = WIC color context of the system sRGB profile; returns 1 on success.
static int imgv_wic_srgb_context(IWICImagingFactory *factory, IWICColorContext **out) {
    *out = NULL;
    IWICColorContext *ctx = NULL;
    if (FAILED(IWICImagingFactory_CreateColorContext(factory, &ctx)) || !ctx) return 0;
    static const WCHAR tail[] = L"\\spool\\drivers\\color\\sRGB Color Space Profile.icm";
    WCHAR path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0u || n + (UINT)(sizeof(tail) / sizeof(WCHAR)) >= MAX_PATH) {
        IWICColorContext_Release(ctx);
        return 0;
    }
    memcpy(path + n, tail, sizeof(tail));
    if (FAILED(IWICColorContext_InitializeFromFilename(ctx, path))) {
        IWICColorContext_Release(ctx);
        return 0;
    }
    *out = ctx;
    return 1;
}

// Color-managed decode of a 4-component (CMYK/YCCK) JPEG into straight RGBA8.
// `target_w`/`target_h` > 0 (below the frame size) request the closest WIC DCT-scaled decode
// covering that size; 0 (or the full size) decodes at full resolution. Returns IMGV_WIC_OK,
// IMGV_WIC_TOO_SMALL (with *out_w/*out_h set) when `rgba` is too small, IMGV_WIC_UNSUPPORTED when
// the frame is not CMYK, or a decode/limit error.
int imgv_wic_decode_cmyk(
    const uint8_t *data, size_t data_len, uint32_t target_w, uint32_t target_h,
    uint8_t *rgba, size_t rgba_len, uint32_t *out_w, uint32_t *out_h
) {
    if (!data || data_len == 0u || !out_w || !out_h || data_len > 0xFFFFFFFFu) return IMGV_WIC_DECODE_ERROR;
    *out_w = 0u;
    *out_h = 0u;

    HRESULT hr_init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int did_init = (hr_init == S_OK || hr_init == S_FALSE);
    if (FAILED(hr_init) && hr_init != RPC_E_CHANGED_MODE) return IMGV_WIC_DECODE_ERROR;

    int result = IMGV_WIC_DECODE_ERROR;
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapSourceTransform *xform = NULL;
    IWICBitmap *mem = NULL;
    IWICFormatConverter *conv = NULL;
    IWICColorContext *srcctx = NULL;
    IWICColorContext *dstctx = NULL;
    IWICColorTransform *ct = NULL;
    uint8_t *cmyk = NULL;
    uint8_t *icc = NULL;
    size_t icc_len = 0u;

    HRESULT hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&factory);
    if (FAILED(hr) || !factory) { result = IMGV_WIC_UNSUPPORTED; goto done; }
    hr = IWICImagingFactory_CreateStream(factory, &stream);
    if (FAILED(hr) || !stream) goto done;
    hr = IWICStream_InitializeFromMemory(stream, (BYTE *)data, (DWORD)data_len);
    if (FAILED(hr)) goto done;
    hr = IWICImagingFactory_CreateDecoderFromStream(factory, (IStream *)stream, NULL, WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || !decoder) { result = IMGV_WIC_UNSUPPORTED; goto done; }

    uint32_t w = 0u, h = 0u;
    result = imgv_wic_select_frame(decoder, &frame, &w, &h);
    if (result != IMGV_WIC_OK) goto done;

    WICPixelFormatGUID pf;
    hr = IWICBitmapFrameDecode_GetPixelFormat(frame, &pf);
    if (FAILED(hr) || !IsEqualGUID(&pf, &GUID_WICPixelFormat32bppCMYK)) { result = IMGV_WIC_UNSUPPORTED; goto done; }

    uint32_t outw = w, outh = h;
    int use_xform = 0;
    if (target_w > 0u && target_h > 0u && (target_w < w || target_h < h)) {
        hr = IWICBitmapFrameDecode_QueryInterface(frame, &IID_IWICBitmapSourceTransform, (void **)&xform);
        if (SUCCEEDED(hr) && xform) {
            UINT cw = target_w > w ? w : target_w;
            UINT ch = target_h > h ? h : target_h;
            if (SUCCEEDED(IWICBitmapSourceTransform_GetClosestSize(xform, &cw, &ch))
                && cw > 0u && ch > 0u && cw <= w && ch <= h) {
                outw = (uint32_t)cw;
                outh = (uint32_t)ch;
                use_xform = (outw != w || outh != h);
            }
        }
    }

    *out_w = outw;
    *out_h = outh;
    uint64_t pixels = (uint64_t)outw * (uint64_t)outh;
    if (pixels > IMGV_WIC_MAX_PIXELS) { result = IMGV_WIC_TOO_LARGE; goto done; }
    uint64_t need = pixels * 4uLL;
    if (!rgba || rgba_len < need) { result = IMGV_WIC_TOO_SMALL; goto done; }

    IWICBitmapSource *src = (IWICBitmapSource *)frame;
    if (use_xform) {
        WICPixelFormatGUID want = pf;
        hr = IWICBitmapSourceTransform_GetClosestPixelFormat(xform, &want);
        if (FAILED(hr) || !IsEqualGUID(&want, &GUID_WICPixelFormat32bppCMYK)) { result = IMGV_WIC_UNSUPPORTED; goto done; }
        UINT stride = outw * 4u;
        size_t cn = (size_t)stride * outh;
        cmyk = (uint8_t *)malloc(cn);
        if (!cmyk) { result = IMGV_WIC_NO_MEMORY; goto done; }
        hr = IWICBitmapSourceTransform_CopyPixels(xform, NULL, outw, outh, &want, WICBitmapTransformRotate0, stride, (UINT)cn, cmyk);
        if (FAILED(hr)) goto done;
        hr = IWICImagingFactory_CreateBitmapFromMemory(factory, outw, outh, &GUID_WICPixelFormat32bppCMYK, stride, (UINT)cn, cmyk, &mem);
        if (FAILED(hr) || !mem) { result = hr == E_OUTOFMEMORY ? IMGV_WIC_NO_MEMORY : IMGV_WIC_DECODE_ERROR; goto done; }
        // The bitmap owns a copy of the samples; drop our staging buffer before color conversion.
        free(cmyk);
        cmyk = NULL;
        src = (IWICBitmapSource *)mem;
    }

    // Preferred: embedded CMYK ICC profile -> sRGB through IWICColorTransform.
    int converted = 0;
    icc = imgv_wic_extract_icc(data, data_len, &icc_len);
    if (icc && icc_len >= 128u && memcmp(icc + 16u, "CMYK", 4u) == 0) {
        if (SUCCEEDED(IWICImagingFactory_CreateColorContext(factory, &srcctx)) && srcctx
            && SUCCEEDED(IWICColorContext_InitializeFromMemory(srcctx, icc, (UINT)icc_len))
            && imgv_wic_srgb_context(factory, &dstctx)
            && SUCCEEDED(IWICImagingFactory_CreateColorTransformer(factory, &ct)) && ct
            && SUCCEEDED(IWICColorTransform_Initialize(ct, src, srcctx, dstctx, &GUID_WICPixelFormat32bppBGRA))
            && SUCCEEDED(IWICColorTransform_CopyPixels(ct, NULL, outw * 4u, (UINT)need, rgba))) {
            converted = 1;
        }
    }
    // Fallback: WIC's built-in CMYK -> BGRA conversion (no usable embedded profile).
    if (!converted) {
        if (FAILED(IWICImagingFactory_CreateFormatConverter(factory, &conv)) || !conv) goto done;
        hr = IWICFormatConverter_Initialize(conv, src, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) goto done;
        hr = IWICFormatConverter_CopyPixels(conv, NULL, outw * 4u, (UINT)need, rgba);
        if (FAILED(hr)) goto done;
    }
    // BGRA -> straight RGBA8 (CMYK JPEGs have no alpha channel).
    for (uint64_t i = 0u; i < pixels; i++) {
        uint8_t b = rgba[i * 4u + 0u];
        uint8_t g = rgba[i * 4u + 1u];
        uint8_t r = rgba[i * 4u + 2u];
        rgba[i * 4u + 0u] = r;
        rgba[i * 4u + 1u] = g;
        rgba[i * 4u + 2u] = b;
        rgba[i * 4u + 3u] = 255u;
    }
    result = IMGV_WIC_OK;

done:
    if (icc) free(icc);
    if (cmyk) free(cmyk);
    if (ct) IWICColorTransform_Release(ct);
    if (dstctx) IWICColorContext_Release(dstctx);
    if (srcctx) IWICColorContext_Release(srcctx);
    if (conv) IWICFormatConverter_Release(conv);
    if (mem) IWICBitmap_Release(mem);
    if (xform) IWICBitmapSourceTransform_Release(xform);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    if (did_init) CoUninitialize();
    return result;
}

// Size probe for [[imgv_wic_decode_cmyk]]: returns IMGV_WIC_TOO_SMALL with the output dimensions.
int imgv_wic_cmyk_info(const uint8_t *data, size_t data_len, uint32_t target_w, uint32_t target_h, uint32_t *out_w, uint32_t *out_h) {
    return imgv_wic_decode_cmyk(data, data_len, target_w, target_h, NULL, 0u, out_w, out_h);
}
