// Windows update shim for imgv: asynchronous WinHTTP GET/download with cancellation,
// incremental CNG (BCrypt) SHA-256 verification, atomic .part -> final rename, path/process/window
// helpers for the update helper, and the helper error dialog.
//
// Return codes shared with update_sys.blood:
//   0 ok
//   1 cancelled
//   2 network / TLS / timeout / WinHTTP failure
//   3 HTTP status is not 200
//   4 response or file larger than the allowed cap (buffer too small)
//   5 local I/O failure (file, hash, process launch, staging/replace)
//   6 SHA-256 checksum mismatch
//   7 invalid argument / URL / path
//
// Only the per-run cancel context is shared state; every other handle/buffer is opened and
// released inside the call. The `cancel` handle is a context from imgv_upd_cancel_new; 0 means
// the call is not cancellable.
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

#include <windows.h>
#include <bcrypt.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define IMGV_UPD_OK 0
#define IMGV_UPD_CANCELLED 1
#define IMGV_UPD_NETWORK 2
#define IMGV_UPD_HTTP_STATUS 3
#define IMGV_UPD_TOO_LARGE 4
#define IMGV_UPD_IO 5
#define IMGV_UPD_CHECKSUM 6
#define IMGV_UPD_INVALID 7

#define UPD_MAX_WIDE_PATH 32767u
#define UPD_MAX_URL_BYTES 65536u
#define UPD_MAX_HEADER_BYTES 65536u
#define UPD_MAX_INPUT_BYTES 1048576u
#define UPD_MAX_ARGS_BYTES 1048576u
#define UPD_MAX_SHA256_CHARS 64u
#define UPD_CONNECT_TIMEOUT_MS 5000u
#define UPD_RECEIVE_TIMEOUT_MS 10000u
#define UPD_HTTP_TOTAL_MS 10000u
#define UPD_DOWNLOAD_TOTAL_MS 120000u
#define UPD_MAX_REDIRECTS 5u
#define UPD_DOWNLOAD_CHUNK 65536u

// ---------------------------------------------------------------------------------------------
// Per-run cancel context and active request list.
// ---------------------------------------------------------------------------------------------

typedef struct UpdOp UpdOp;

typedef struct UpdCancel {
    SRWLOCK lock;
    HANDLE event; // manual-reset cancel event
    UpdOp *ops;   // active requests, guarded by lock
} UpdCancel;

typedef enum UpdPending {
    UPD_PENDING_NONE = 0,
    UPD_PENDING_SEND = 1,
    UPD_PENDING_RECEIVE = 2,
    UPD_PENDING_QUERY = 3,
    UPD_PENDING_READ = 4,
} UpdPending;

struct UpdOp {
    UpdOp *next;
    HINTERNET hRequest; // guarded by cancel lock when a context is present
    HANDLE done;        // manual-reset completion event for one async step
    HANDLE closed;      // manual-reset event set by WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING
    volatile LONG pending;
    volatile LONG failed;
    volatile LONG secure_failure;
    DWORD winhttp_error;
    DWORD read_bytes;
    DWORD data_available;
};

uint64_t imgv_upd_cancel_new(void) {
    UpdCancel *ctx = (UpdCancel *)calloc(1u, sizeof(UpdCancel));
    if (!ctx) return 0u;
    InitializeSRWLock(&ctx->lock);
    ctx->event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ctx->event) {
        free(ctx);
        return 0u;
    }
    return (uint64_t)(uintptr_t)ctx;
}

void imgv_upd_cancel_signal(uint64_t handle) {
    if (handle == 0u) return;
    UpdCancel *ctx = (UpdCancel *)(uintptr_t)handle;
    AcquireSRWLockExclusive(&ctx->lock);
    for (UpdOp *op = ctx->ops; op != NULL; op = op->next) {
        if (op->hRequest != NULL) {
            HINTERNET h = op->hRequest;
            op->hRequest = NULL;
            (void)WinHttpCloseHandle(h);
        }
    }
    (void)SetEvent(ctx->event);
    ReleaseSRWLockExclusive(&ctx->lock);
}

void imgv_upd_cancel_free(uint64_t handle) {
    if (handle == 0u) return;
    UpdCancel *ctx = (UpdCancel *)(uintptr_t)handle;
    if (ctx->event != NULL) {
        (void)CloseHandle(ctx->event);
        ctx->event = NULL;
    }
    free(ctx);
}

static bool upd_cancel_signaled(UpdCancel *ctx) {
    if (!ctx) return false;
    AcquireSRWLockShared(&ctx->lock);
    bool signaled = WaitForSingleObject(ctx->event, 0u) == WAIT_OBJECT_0;
    ReleaseSRWLockShared(&ctx->lock);
    return signaled;
}

// ---------------------------------------------------------------------------------------------
// UTF-8 / UTF-16 conversion and output buffer helpers.
// ---------------------------------------------------------------------------------------------

static bool upd_utf8_to_wide_n(const uint8_t *s, size_t len, wchar_t **out, size_t *out_len) {
    if (!out) return false;
    *out = NULL;
    if (out_len) *out_len = 0u;
    if (len == 0u) {
        wchar_t *empty = (wchar_t *)calloc(1u, sizeof(wchar_t));
        if (!empty) return false;
        *out = empty;
        return true;
    }
    if (!s || len > (size_t)INT32_MAX) return false;
    if (memchr(s, 0, len) != NULL) return false;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)len, NULL, 0);
    if (n <= 0) return false;
    wchar_t *w = (wchar_t *)calloc((size_t)n + 1u, sizeof(wchar_t));
    if (!w) return false;
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)len, w, n);
    if (got != n) {
        free(w);
        return false;
    }
    w[n] = L'\0';
    *out = w;
    if (out_len) *out_len = (size_t)n;
    return true;
}

static bool upd_wide_to_utf8_alloc(const wchar_t *w, size_t wlen, uint8_t **out, size_t *out_len) {
    if (!out || !out_len || !w) return false;
    *out = NULL;
    *out_len = 0u;
    if (wlen == 0u) {
        uint8_t *empty = (uint8_t *)calloc(1u, 1u);
        if (!empty) return false;
        *out = empty;
        return true;
    }
    if (wlen > (size_t)INT32_MAX) return false;
    for (size_t i = 0u; i < wlen; i++) {
        if (w[i] == L'\0') return false;
    }
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, (int)wlen, NULL, 0, NULL, NULL);
    if (n <= 0) return false;
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (!b) return false;
    int got = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, (int)wlen, (char *)b, n, NULL, NULL);
    if (got != n) {
        free(b);
        return false;
    }
    *out = b;
    *out_len = (size_t)n;
    return true;
}

static int upd_copy_out(const uint8_t *data, size_t len, uint8_t *out, size_t cap, uint64_t *out_len) {
    if (!out || !out_len || cap == 0u) return IMGV_UPD_INVALID;
    *out_len = 0u;
    if (len == 0u) return IMGV_UPD_OK;
    if (!data) return IMGV_UPD_IO;
    if (len > cap) return IMGV_UPD_TOO_LARGE;
    memcpy(out, data, len);
    *out_len = (uint64_t)len;
    return IMGV_UPD_OK;
}

static int upd_path_utf8_to_wide(const uint8_t *s, size_t len, wchar_t **out) {
    if (!out) return IMGV_UPD_INVALID;
    *out = NULL;
    if (!s || len == 0u || len > UPD_MAX_INPUT_BYTES) return IMGV_UPD_INVALID;
    wchar_t *w = NULL;
    size_t wlen = 0u;
    if (!upd_utf8_to_wide_n(s, len, &w, &wlen)) return IMGV_UPD_INVALID;
    if (wlen == 0u || wlen > UPD_MAX_WIDE_PATH) {
        free(w);
        return IMGV_UPD_INVALID;
    }
    *out = w;
    return IMGV_UPD_OK;
}

static int upd_append_wide_suffix(const wchar_t *base, const wchar_t *suffix, wchar_t **out) {
    if (!base || !suffix || !out) return IMGV_UPD_INVALID;
    *out = NULL;
    size_t bl = wcslen(base);
    size_t sl = wcslen(suffix);
    if (bl > UPD_MAX_WIDE_PATH || sl > UPD_MAX_WIDE_PATH - bl) return IMGV_UPD_INVALID;
    wchar_t *w = (wchar_t *)malloc((bl + sl + 1u) * sizeof(wchar_t));
    if (!w) return IMGV_UPD_IO;
    memcpy(w, base, bl * sizeof(wchar_t));
    memcpy(w + bl, suffix, (sl + 1u) * sizeof(wchar_t));
    *out = w;
    return IMGV_UPD_OK;
}

static bool upd_get_module_path_wide(wchar_t **out, size_t *out_len) {
    if (!out || !out_len) return false;
    *out = NULL;
    *out_len = 0u;
    DWORD cap = 512u;
    while (cap <= UPD_MAX_WIDE_PATH) {
        wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
        if (!buf) return false;
        DWORD n = GetModuleFileNameW(NULL, buf, cap);
        if (n == 0u) {
            free(buf);
            return false;
        }
        if (n < cap) {
            buf[n] = L'\0';
            *out = buf;
            *out_len = (size_t)n;
            return true;
        }
        free(buf);
        if (cap >= UPD_MAX_WIDE_PATH) break;
        DWORD next = cap * 2u;
        if (next > UPD_MAX_WIDE_PATH) next = UPD_MAX_WIDE_PATH;
        cap = next;
    }
    return false;
}

static int upd_get_full_path_wide(const wchar_t *in, wchar_t **out) {
    if (!in || !out) return IMGV_UPD_INVALID;
    *out = NULL;
    if (wcslen(in) == 0u || wcslen(in) > UPD_MAX_WIDE_PATH) return IMGV_UPD_INVALID;
    DWORD cap = 512u;
    for (;;) {
        wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
        if (!buf) return IMGV_UPD_IO;
        DWORD n = GetFullPathNameW(in, cap, buf, NULL);
        if (n == 0u) {
            free(buf);
            return IMGV_UPD_IO;
        }
        if (n < cap) {
            buf[n] = L'\0';
            *out = buf;
            return IMGV_UPD_OK;
        }
        free(buf);
        if (n >= UPD_MAX_WIDE_PATH) return IMGV_UPD_INVALID;
        DWORD next = n + 1u;
        if (next <= cap) next = cap * 2u;
        if (next > UPD_MAX_WIDE_PATH) next = UPD_MAX_WIDE_PATH;
        cap = next;
    }
}

// ---------------------------------------------------------------------------------------------
// Input validation: HTTPS URL, headers, SHA-256 hex.
// ---------------------------------------------------------------------------------------------

static bool upd_is_ascii_hex(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static uint8_t upd_hex_lower(uint8_t c) {
    if (c >= 'A' && c <= 'F') return (uint8_t)(c - 'A' + 'a');
    return c;
}

static bool upd_parse_sha256(const uint8_t *s, size_t len, char out[65]) {
    if (!s || len != UPD_MAX_SHA256_CHARS) return false;
    for (size_t i = 0u; i < UPD_MAX_SHA256_CHARS; i++) {
        if (!upd_is_ascii_hex(s[i])) return false;
        out[i] = (char)upd_hex_lower(s[i]);
    }
    out[64] = '\0';
    return true;
}

// Validates URL bytes and converts to wide. Requires an https:// URL with a non-empty host.
static int upd_url_to_wide(const uint8_t *url, size_t url_len, wchar_t **out) {
    if (!out) return IMGV_UPD_INVALID;
    *out = NULL;
    if (!url || url_len == 0u || url_len > UPD_MAX_URL_BYTES) return IMGV_UPD_INVALID;
    if (url_len < 9u) return IMGV_UPD_INVALID;
    static const char scheme[] = "https://";
    for (size_t i = 0u; i < 8u; i++) {
        uint8_t c = url[i];
        if (c >= 'A' && c <= 'Z') c = (uint8_t)(c - 'A' + 'a');
        if (c != (uint8_t)scheme[i]) return IMGV_UPD_INVALID;
    }
    for (size_t i = 0u; i < url_len; i++) {
        uint8_t c = url[i];
        if (c <= 0x20u || c >= 0x7fu || c == '\\') return IMGV_UPD_INVALID;
    }
    wchar_t *w = NULL;
    size_t wlen = 0u;
    if (!upd_utf8_to_wide_n(url, url_len, &w, &wlen)) return IMGV_UPD_INVALID;
    *out = w;
    return IMGV_UPD_OK;
}

// Validates LF-separated "Name: value" header lines (CR, NUL, other controls and non-ASCII are
// rejected; each line must start with an RFC 7230 token name) and builds a CRLF-terminated wide
// header block for WinHTTP.
static int upd_headers_to_wide(const uint8_t *headers, size_t headers_len, wchar_t **out) {
    if (!out) return IMGV_UPD_INVALID;
    *out = NULL;
    if (headers_len == 0u) return IMGV_UPD_OK;
    if (!headers || headers_len > UPD_MAX_HEADER_BYTES) return IMGV_UPD_INVALID;
    if (memchr(headers, 0, headers_len) != NULL) return IMGV_UPD_INVALID;
    if (memchr(headers, '\r', headers_len) != NULL) return IMGV_UPD_INVALID;

    size_t lines = 1u;
    for (size_t i = 0u; i < headers_len; i++) {
        if (headers[i] == '\n') lines++;
    }
    if (lines > 128u) return IMGV_UPD_INVALID;
    if (headers_len > UPD_MAX_WIDE_PATH / 2u) return IMGV_UPD_INVALID;
    wchar_t *w = (wchar_t *)malloc((headers_len + lines * 2u + 1u) * sizeof(wchar_t));
    if (!w) return IMGV_UPD_IO;
    size_t wi = 0u;
    size_t start = 0u;
    for (size_t line = 0u; line < lines; line++) {
        size_t end = start;
        while (end < headers_len && headers[end] != '\n') end++;
        if (end == start) {
            free(w);
            return IMGV_UPD_INVALID;
        }
        // Header name: non-empty tchar token followed immediately by ':'.
        size_t colon = start;
        while (colon < end && headers[colon] != ':') {
            uint8_t c = headers[colon];
            bool tchar = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                || c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\''
                || c == '*' || c == '+' || c == '-' || c == '.' || c == '^' || c == '_'
                || c == '`' || c == '|' || c == '~';
            if (!tchar) {
                free(w);
                return IMGV_UPD_INVALID;
            }
            colon++;
        }
        if (colon == start || colon >= end || headers[colon] != ':') {
            free(w);
            return IMGV_UPD_INVALID;
        }
        for (size_t i = start; i < end; i++) {
            uint8_t c = headers[i];
            if (c != '\t' && (c < 0x20u || c >= 0x7fu)) {
                free(w);
                return IMGV_UPD_INVALID;
            }
            w[wi++] = (wchar_t)c;
        }
        w[wi++] = L'\r';
        w[wi++] = L'\n';
        start = end + 1u;
    }
    w[wi] = L'\0';
    *out = w;
    return IMGV_UPD_OK;
}

// ---------------------------------------------------------------------------------------------
// Asynchronous WinHTTP request.
// ---------------------------------------------------------------------------------------------

static void CALLBACK upd_status_callback(
    HINTERNET hInternet,
    DWORD_PTR dwContext,
    DWORD dwInternetStatus,
    LPVOID lpvStatusInformation,
    DWORD dwStatusInformationLength
) {
    (void)hInternet;
    UpdOp *op = (UpdOp *)(uintptr_t)dwContext;
    if (!op) return;
    switch (dwInternetStatus) {
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        if (op->pending == UPD_PENDING_SEND) {
            op->pending = UPD_PENDING_NONE;
            (void)SetEvent(op->done);
        }
        break;
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        if (op->pending == UPD_PENDING_RECEIVE) {
            op->pending = UPD_PENDING_NONE;
            (void)SetEvent(op->done);
        }
        break;
    case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
        if (op->pending == UPD_PENDING_QUERY) {
            DWORD avail = 0u;
            if (lpvStatusInformation && dwStatusInformationLength >= sizeof(DWORD)) {
                memcpy(&avail, lpvStatusInformation, sizeof(DWORD));
            }
            op->data_available = avail;
            op->pending = UPD_PENDING_NONE;
            (void)SetEvent(op->done);
        }
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        if (op->pending == UPD_PENDING_READ) {
            op->read_bytes = dwStatusInformationLength;
            op->pending = UPD_PENDING_NONE;
            (void)SetEvent(op->done);
        }
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
        if (op->pending != UPD_PENDING_NONE) {
            if (lpvStatusInformation && dwStatusInformationLength >= sizeof(WINHTTP_ASYNC_RESULT)) {
                WINHTTP_ASYNC_RESULT res;
                memcpy(&res, lpvStatusInformation, sizeof(res));
                op->winhttp_error = res.dwError;
            }
            op->failed = 1;
            op->pending = UPD_PENDING_NONE;
            (void)SetEvent(op->done);
        }
        break;
    case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE:
        if (op->pending != UPD_PENDING_NONE) {
            op->secure_failure = 1;
            op->failed = 1;
            op->pending = UPD_PENDING_NONE;
            (void)SetEvent(op->done);
        }
        break;
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING: {
        // Last callback for this handle: wake cleanup so it can release the op context.
        HANDLE ev = op->closed;
        if (ev) (void)SetEvent(ev);
        break;
    }
    default:
        break;
    }
}

// Waits for the active async step or the cancel event until `deadline`.
// Returns 0 when the step completed, 1 cancelled, 2 timeout/error.
static int upd_wait_step(UpdCancel *ctx, UpdOp *op, ULONGLONG deadline) {
    for (;;) {
        if (ctx && WaitForSingleObject(ctx->event, 0u) == WAIT_OBJECT_0) return IMGV_UPD_CANCELLED;
        ULONGLONG now = GetTickCount64();
        if (now >= deadline) return IMGV_UPD_NETWORK;
        ULONGLONG remain = deadline - now;
        DWORD wait_ms = remain > 0xFFFFFFFFull ? 0xFFFFFFFFu : (DWORD)remain;
        HANDLE handles[2];
        DWORD count = 0u;
        handles[count++] = op->done;
        if (ctx) handles[count++] = ctx->event;
        DWORD r = WaitForMultipleObjects(count, handles, FALSE, wait_ms);
        if (r == WAIT_FAILED) return IMGV_UPD_NETWORK;
        if (ctx && WaitForSingleObject(ctx->event, 0u) == WAIT_OBJECT_0) return IMGV_UPD_CANCELLED;
        if (r == WAIT_TIMEOUT) return IMGV_UPD_NETWORK;
        if (r == WAIT_OBJECT_0) return IMGV_UPD_OK;
        return IMGV_UPD_NETWORK;
    }
}

// Takes the cancel lock, verifies the request is still live and not cancelled, resets the step
// completion event and marks the pending step before starting an async WinHTTP call.
// On true the caller holds the cancel lock and must call upd_step_leave after the API call.
static bool upd_step_enter(UpdCancel *ctx, UpdOp *op, LONG pending) {
    if (ctx) AcquireSRWLockExclusive(&ctx->lock);
    if (ctx && WaitForSingleObject(ctx->event, 0u) == WAIT_OBJECT_0) {
        ReleaseSRWLockExclusive(&ctx->lock);
        return false;
    }
    if (!op->hRequest) {
        if (ctx) ReleaseSRWLockExclusive(&ctx->lock);
        return false;
    }
    (void)ResetEvent(op->done);
    op->failed = 0;
    op->secure_failure = 0;
    op->winhttp_error = 0;
    op->read_bytes = 0;
    op->data_available = 0;
    op->pending = pending;
    return true;
}

static void upd_step_leave(UpdCancel *ctx, UpdOp *op, bool call_ok) {
    if (!call_ok) op->pending = UPD_PENDING_NONE;
    if (ctx) ReleaseSRWLockExclusive(&ctx->lock);
}

static int upd_step_finish(UpdCancel *ctx, UpdOp *op, int waited) {
    if (waited != IMGV_UPD_OK) return waited;
    if (ctx) {
        AcquireSRWLockShared(&ctx->lock);
        bool cancelled = WaitForSingleObject(ctx->event, 0u) == WAIT_OBJECT_0;
        ReleaseSRWLockShared(&ctx->lock);
        if (cancelled) return IMGV_UPD_CANCELLED;
    }
    if (op->failed) return IMGV_UPD_NETWORK;
    return IMGV_UPD_OK;
}

static int upd_step_send(UpdCancel *ctx, UpdOp *op, const wchar_t *headers, DWORD headers_len, ULONGLONG deadline) {
    if (!upd_step_enter(ctx, op, UPD_PENDING_SEND)) return IMGV_UPD_CANCELLED;
    BOOL ok = WinHttpSendRequest(
        op->hRequest, headers, headers_len, WINHTTP_NO_REQUEST_DATA, 0u, 0u,
        (DWORD_PTR)(uintptr_t)op
    );
    upd_step_leave(ctx, op, ok != FALSE);
    if (!ok) return IMGV_UPD_NETWORK;
    return upd_step_finish(ctx, op, upd_wait_step(ctx, op, deadline));
}

static int upd_step_receive(UpdCancel *ctx, UpdOp *op, ULONGLONG deadline) {
    if (!upd_step_enter(ctx, op, UPD_PENDING_RECEIVE)) return IMGV_UPD_CANCELLED;
    BOOL ok = WinHttpReceiveResponse(op->hRequest, NULL);
    upd_step_leave(ctx, op, ok != FALSE);
    if (!ok) return IMGV_UPD_NETWORK;
    return upd_step_finish(ctx, op, upd_wait_step(ctx, op, deadline));
}

static int upd_step_query(UpdCancel *ctx, UpdOp *op, ULONGLONG deadline, DWORD *out_avail) {
    if (!out_avail) return IMGV_UPD_INVALID;
    *out_avail = 0u;
    if (!upd_step_enter(ctx, op, UPD_PENDING_QUERY)) return IMGV_UPD_CANCELLED;
    BOOL ok = WinHttpQueryDataAvailable(op->hRequest, NULL);
    upd_step_leave(ctx, op, ok != FALSE);
    if (!ok) return IMGV_UPD_NETWORK;
    int r = upd_step_finish(ctx, op, upd_wait_step(ctx, op, deadline));
    if (r == IMGV_UPD_OK) *out_avail = op->data_available;
    return r;
}

static int upd_step_read(UpdCancel *ctx, UpdOp *op, uint8_t *buf, DWORD want, ULONGLONG deadline, DWORD *out_read) {
    if (!out_read || !buf || want == 0u) return IMGV_UPD_INVALID;
    *out_read = 0u;
    if (!upd_step_enter(ctx, op, UPD_PENDING_READ)) return IMGV_UPD_CANCELLED;
    BOOL ok = WinHttpReadData(op->hRequest, buf, want, NULL);
    upd_step_leave(ctx, op, ok != FALSE);
    if (!ok) return IMGV_UPD_NETWORK;
    int r = upd_step_finish(ctx, op, upd_wait_step(ctx, op, deadline));
    if (r == IMGV_UPD_OK) *out_read = op->read_bytes;
    return r;
}

static bool upd_write_all(HANDLE file, const uint8_t *data, size_t len) {
    size_t at = 0u;
    while (at < len) {
        DWORD chunk = (DWORD)((len - at) > 0xFFFFFFFFu ? 0xFFFFFFFFu : (len - at));
        DWORD written = 0u;
        if (!WriteFile(file, data + at, chunk, &written, NULL) || written == 0u) return false;
        at += (size_t)written;
    }
    return true;
}

// Performs an asynchronous HTTPS GET. In buffer mode writes the body to `out` (cap `cap`); in
// download mode writes chunks to `file` and feeds `hash` with the same bytes (cap `max_bytes`).
// Returns an IMGV_UPD_* code; on success `*written` is the body length.
static int upd_https_get(
    const uint8_t *url, size_t url_len,
    const uint8_t *headers, size_t headers_len,
    bool download_mode,
    uint8_t *out, size_t cap, uint64_t max_bytes,
    HANDLE file, BCRYPT_HASH_HANDLE hash,
    uint64_t cancel_handle, uint64_t *written
) {
    if (written) *written = 0u;
    if (!written) return IMGV_UPD_INVALID;
    if (!download_mode && (!out || cap == 0u)) return IMGV_UPD_INVALID;
    if (download_mode && (!file || !hash || max_bytes == 0u)) return IMGV_UPD_INVALID;

    int result = IMGV_UPD_INVALID;
    wchar_t *wurl = NULL;
    wchar_t *whdrs = NULL;
    wchar_t *host = NULL;
    wchar_t *target = NULL;
    HINTERNET hSession = NULL;
    HINTERNET hConnect = NULL;
    HINTERNET hRequest = NULL;
    uint8_t *chunk = NULL;
    UpdOp op;
    memset(&op, 0, sizeof(op));
    bool registered = false;
    bool callback_set = false;
    bool request_created = false;
    UpdCancel *cancel = cancel_handle != 0u ? (UpdCancel *)(uintptr_t)cancel_handle : NULL;

    if (cancel && upd_cancel_signaled(cancel)) return IMGV_UPD_CANCELLED;

    result = upd_url_to_wide(url, url_len, &wurl);
    if (result != IMGV_UPD_OK) goto done;
    result = upd_headers_to_wide(headers, headers_len, &whdrs);
    if (result != IMGV_UPD_OK) goto done;

    URL_COMPONENTS uc;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = (DWORD)-1;
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUserNameLength = (DWORD)-1;
    uc.dwPasswordLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0u, 0u, &uc)) {
        result = IMGV_UPD_INVALID;
        goto done;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS || uc.dwHostNameLength == 0u
        || uc.dwUserNameLength != 0u || uc.dwPasswordLength != 0u) {
        result = IMGV_UPD_INVALID;
        goto done;
    }
    if ((size_t)uc.dwHostNameLength > UPD_MAX_WIDE_PATH
        || (size_t)uc.dwUrlPathLength + (size_t)uc.dwExtraInfoLength > UPD_MAX_WIDE_PATH) {
        result = IMGV_UPD_INVALID;
        goto done;
    }
    host = (wchar_t *)malloc(((size_t)uc.dwHostNameLength + 1u) * sizeof(wchar_t));
    if (!host) {
        result = IMGV_UPD_IO;
        goto done;
    }
    memcpy(host, uc.lpszHostName, (size_t)uc.dwHostNameLength * sizeof(wchar_t));
    host[uc.dwHostNameLength] = L'\0';

    INTERNET_PORT port = uc.nPort != 0u ? uc.nPort : INTERNET_DEFAULT_HTTPS_PORT;
    size_t path_len = (size_t)uc.dwUrlPathLength;
    size_t extra_len = (size_t)uc.dwExtraInfoLength;
    size_t target_len = (path_len == 0u ? 1u : path_len) + extra_len;
    target = (wchar_t *)malloc((target_len + 1u) * sizeof(wchar_t));
    if (!target) {
        result = IMGV_UPD_IO;
        goto done;
    }
    size_t ti = 0u;
    if (path_len == 0u) {
        target[ti++] = L'/';
    } else {
        memcpy(target, uc.lpszUrlPath, path_len * sizeof(wchar_t));
        ti = path_len;
    }
    if (extra_len > 0u) {
        memcpy(target + ti, uc.lpszExtraInfo, extra_len * sizeof(wchar_t));
        ti += extra_len;
    }
    target[ti] = L'\0';

    ULONGLONG start = GetTickCount64();
    ULONGLONG total_ms = download_mode ? (ULONGLONG)UPD_DOWNLOAD_TOTAL_MS : (ULONGLONG)UPD_HTTP_TOTAL_MS;
    ULONGLONG deadline = start + total_ms;

    op.done = CreateEventW(NULL, TRUE, FALSE, NULL);
    op.closed = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!op.done || !op.closed) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }

    hSession = WinHttpOpen(
        L"imgv-updater/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC
    );
    if (!hSession) {
        hSession = WinHttpOpen(
            L"imgv-updater/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC
        );
    }
    if (!hSession) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    (void)WinHttpSetTimeouts(
        hSession, (int)UPD_CONNECT_TIMEOUT_MS, (int)UPD_CONNECT_TIMEOUT_MS,
        (int)UPD_RECEIVE_TIMEOUT_MS, (int)UPD_RECEIVE_TIMEOUT_MS
    );

    hConnect = WinHttpConnect(hSession, host, port, 0u);
    if (!hConnect) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    hRequest = WinHttpOpenRequest(
        hConnect, L"GET", target, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE
    );
    if (!hRequest) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    request_created = true;

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    if (!WinHttpSetOption(
            hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy))) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    DWORD max_redirects = UPD_MAX_REDIRECTS;
    if (!WinHttpSetOption(
            hRequest, WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS, &max_redirects, sizeof(max_redirects))) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    DWORD receive_response_timeout = UPD_RECEIVE_TIMEOUT_MS;
    (void)WinHttpSetOption(
        hRequest, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &receive_response_timeout,
        sizeof(receive_response_timeout)
    );
    DWORD_PTR context = (DWORD_PTR)(uintptr_t)&op;
    (void)WinHttpSetOption(hRequest, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context));
    DWORD cb_flags = WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE
        | WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE
        | WINHTTP_CALLBACK_FLAG_DATA_AVAILABLE
        | WINHTTP_CALLBACK_FLAG_READ_COMPLETE
        | WINHTTP_CALLBACK_FLAG_REQUEST_ERROR
        | WINHTTP_CALLBACK_FLAG_SECURE_FAILURE
        | WINHTTP_CALLBACK_FLAG_HANDLES;
    if (WinHttpSetStatusCallback(hRequest, upd_status_callback, cb_flags, 0u) == WINHTTP_INVALID_STATUS_CALLBACK) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    callback_set = true;

    // Publish the request handle to the cancel context (or attach it with no context).
    if (cancel) {
        AcquireSRWLockExclusive(&cancel->lock);
        if (WaitForSingleObject(cancel->event, 0u) == WAIT_OBJECT_0) {
            ReleaseSRWLockExclusive(&cancel->lock);
            result = IMGV_UPD_CANCELLED;
            goto done;
        }
        op.hRequest = hRequest;
        op.next = cancel->ops;
        cancel->ops = &op;
        registered = true;
        ReleaseSRWLockExclusive(&cancel->lock);
    } else {
        op.hRequest = hRequest;
    }

    // Send (headers are NUL-terminated wide when present; -1L selects NUL-terminated length).
    result = upd_step_send(cancel, &op, whdrs, whdrs ? (DWORD)-1 : 0u, deadline);
    if (result != IMGV_UPD_OK) goto done;

    result = upd_step_receive(cancel, &op, deadline);
    if (result != IMGV_UPD_OK) goto done;

    uint64_t limit = download_mode ? max_bytes : (uint64_t)cap;
    DWORD status_code = 0u;
    DWORD status_size = (DWORD)sizeof(status_code);
    ULONGLONG content_length = 0u;
    DWORD content_size = (DWORD)sizeof(content_length);
    if (cancel) AcquireSRWLockExclusive(&cancel->lock);
    if (cancel && WaitForSingleObject(cancel->event, 0u) == WAIT_OBJECT_0) {
        ReleaseSRWLockExclusive(&cancel->lock);
        result = IMGV_UPD_CANCELLED;
        goto done;
    }
    if (!op.hRequest) {
        if (cancel) ReleaseSRWLockExclusive(&cancel->lock);
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    BOOL have_status = WinHttpQueryHeaders(
        op.hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size, WINHTTP_NO_HEADER_INDEX
    );
    BOOL have_length = have_status
        ? WinHttpQueryHeaders(
              op.hRequest, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64,
              WINHTTP_HEADER_NAME_BY_INDEX, &content_length, &content_size, WINHTTP_NO_HEADER_INDEX)
        : FALSE;
    if (cancel) ReleaseSRWLockExclusive(&cancel->lock);
    if (!have_status) {
        result = IMGV_UPD_NETWORK;
        goto done;
    }
    if (status_code != 200u) {
        result = IMGV_UPD_HTTP_STATUS;
        goto done;
    }
    if (have_length && (uint64_t)content_length > limit) {
        result = IMGV_UPD_TOO_LARGE;
        goto done;
    }

    if (download_mode) {
        chunk = (uint8_t *)malloc(UPD_DOWNLOAD_CHUNK);
        if (!chunk) {
            result = IMGV_UPD_IO;
            goto done;
        }
    }

    uint64_t total = 0u;
    for (;;) {
        DWORD avail = 0u;
        result = upd_step_query(cancel, &op, deadline, &avail);
        if (result != IMGV_UPD_OK) goto done;
        if (avail == 0u) break;
        if ((uint64_t)avail > limit - total) {
            result = IMGV_UPD_TOO_LARGE;
            goto done;
        }
        DWORD want = avail;
        uint8_t *dst = NULL;
        if (download_mode) {
            if ((size_t)want > UPD_DOWNLOAD_CHUNK) want = UPD_DOWNLOAD_CHUNK;
            dst = chunk;
        } else {
            dst = out + (size_t)total;
        }
        DWORD got = 0u;
        result = upd_step_read(cancel, &op, dst, want, deadline, &got);
        if (result != IMGV_UPD_OK) goto done;
        if (got == 0u) break;
        if (got > want || (uint64_t)got > limit - total) {
            result = IMGV_UPD_TOO_LARGE;
            goto done;
        }
        if (download_mode) {
            if (!upd_write_all(file, chunk, (size_t)got)) {
                result = IMGV_UPD_IO;
                goto done;
            }
            NTSTATUS st = BCryptHashData(hash, chunk, got, 0u);
            if (st < 0) {
                result = IMGV_UPD_IO;
                goto done;
            }
        }
        total += (uint64_t)got;
    }

    if (cancel && upd_cancel_signaled(cancel)) {
        result = IMGV_UPD_CANCELLED;
        goto done;
    }
    *written = total;
    result = IMGV_UPD_OK;

done:
    HINTERNET hReq = NULL;
    if (cancel) {
        AcquireSRWLockExclusive(&cancel->lock);
        bool was_registered = registered;
        if (registered) {
            UpdOp **pp = &cancel->ops;
            while (*pp && *pp != &op) pp = &(*pp)->next;
            if (*pp == &op) *pp = op.next;
            registered = false;
        }
        // When registered, the cancel context owns the request handle: signal may already
        // have closed it and cleared op.hRequest. Before registration, hRequest is ours.
        hReq = was_registered ? op.hRequest : hRequest;
        op.hRequest = NULL;
        hRequest = NULL;
        ReleaseSRWLockExclusive(&cancel->lock);
    } else {
        hReq = hRequest;
        op.hRequest = NULL;
        hRequest = NULL;
    }
    if (hReq) (void)WinHttpCloseHandle(hReq);
    if (callback_set && request_created && op.closed) {
        // HANDLE_CLOSING is the last callback for the request handle; waiting for it ensures
        // the callback thread no longer references the stack-resident op context.
        (void)WaitForSingleObject(op.closed, 10000u);
    }
    if (hConnect) (void)WinHttpCloseHandle(hConnect);
    if (hSession) (void)WinHttpCloseHandle(hSession);
    if (op.closed) (void)CloseHandle(op.closed);
    if (op.done) (void)CloseHandle(op.done);
    if (chunk) free(chunk);
    if (target) free(target);
    if (host) free(host);
    if (whdrs) free(whdrs);
    if (wurl) free(wurl);
    return result;
}

int32_t imgv_upd_http_get(
    const uint8_t *url, size_t url_len,
    const uint8_t *headers, size_t headers_len,
    uint8_t *out_buf, size_t cap,
    uint64_t *out_len, uint64_t cancel
) {
    if (out_len) *out_len = 0u;
    if (!url || url_len == 0u || !out_len || !out_buf || cap == 0u) return IMGV_UPD_INVALID;
    if (headers_len > 0u && !headers) return IMGV_UPD_INVALID;
    size_t written = 0u;
    int rc = upd_https_get(
        url, url_len, headers, headers_len, false, out_buf, cap, 0u, NULL, NULL, cancel, &written
    );
    if (rc == IMGV_UPD_OK) *out_len = (uint64_t)written;
    return (int32_t)rc;
}

// ---------------------------------------------------------------------------------------------
// Download: stream to <dest>.part, hash incrementally, verify, then atomic replace.
// ---------------------------------------------------------------------------------------------

int32_t imgv_upd_download(
    const uint8_t *url, size_t url_len,
    const uint8_t *dest_path, size_t dest_len,
    const uint8_t *expected_sha256, size_t sha_len,
    uint64_t max_bytes, uint64_t cancel_handle
) {
    char expected_hex[65];
    if (!url || url_len == 0u || !dest_path || dest_len == 0u || !expected_sha256) {
        return IMGV_UPD_INVALID;
    }
    if (!upd_parse_sha256(expected_sha256, sha_len, expected_hex)) return IMGV_UPD_INVALID;
    if (max_bytes == 0u || max_bytes > (uint64_t)SIZE_MAX) return IMGV_UPD_INVALID;

    int result = IMGV_UPD_INVALID;
    wchar_t *dest = NULL;
    wchar_t *part = NULL;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool part_created = false;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    uint8_t *hash_obj = NULL;
    DWORD hash_obj_len = 0u;
    DWORD hash_obj_result = 0u;
    uint8_t digest[32];
    UpdCancel *cancel = cancel_handle != 0u ? (UpdCancel *)(uintptr_t)cancel_handle : NULL;

    if (cancel && upd_cancel_signaled(cancel)) return IMGV_UPD_CANCELLED;

    // Validate the URL scheme before touching the destination path or creating any file.
    wchar_t *url_check = NULL;
    int url_rc = upd_url_to_wide(url, url_len, &url_check);
    if (url_rc != IMGV_UPD_OK) return (int32_t)url_rc;
    free(url_check);

    result = upd_path_utf8_to_wide(dest_path, dest_len, &dest);
    if (result != IMGV_UPD_OK) goto done;
    result = upd_append_wide_suffix(dest, L".part", &part);
    if (result != IMGV_UPD_OK) goto done;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0u) < 0) {
        alg = NULL;
        result = IMGV_UPD_IO;
        goto done;
    }
    if (BCryptGetProperty(
            alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&hash_obj_len, sizeof(hash_obj_len),
            &hash_obj_result, 0u) < 0 || hash_obj_len == 0u || hash_obj_len > 4096u) {
        result = IMGV_UPD_IO;
        goto done;
    }
    hash_obj = (uint8_t *)malloc(hash_obj_len > 0u ? hash_obj_len : 1u);
    if (!hash_obj) {
        result = IMGV_UPD_IO;
        goto done;
    }
    if (BCryptCreateHash(alg, &hash, hash_obj, hash_obj_len, NULL, 0u, 0u) < 0) {
        hash = NULL;
        result = IMGV_UPD_IO;
        goto done;
    }

    file = CreateFileW(
        part, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL
    );
    if (file == INVALID_HANDLE_VALUE) {
        file = INVALID_HANDLE_VALUE;
        result = IMGV_UPD_IO;
        goto done;
    }
    part_created = true;

    uint64_t written = 0u;
    result = upd_https_get(
        url, url_len, NULL, 0u, true, NULL, 0u, max_bytes, file, hash, cancel_handle, &written
    );
    if (result != IMGV_UPD_OK) goto done;

    if (BCryptFinishHash(hash, digest, (ULONG)sizeof(digest), 0u) < 0) {
        result = IMGV_UPD_IO;
        goto done;
    }

    char computed_hex[65];
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; i++) {
        computed_hex[i * 2u] = digits[(digest[i] >> 4u) & 0x0fu];
        computed_hex[i * 2u + 1u] = digits[digest[i] & 0x0fu];
    }
    computed_hex[64] = '\0';
    uint8_t diff = 0u;
    for (size_t i = 0u; i < 64u; i++) {
        diff = (uint8_t)(diff | (uint8_t)(computed_hex[i] ^ expected_hex[i]));
    }
    if (diff != 0u) {
        result = IMGV_UPD_CHECKSUM;
        goto done;
    }

    if (!FlushFileBuffers(file)) {
        result = IMGV_UPD_IO;
        goto done;
    }
    if (!CloseHandle(file)) {
        file = INVALID_HANDLE_VALUE;
        result = IMGV_UPD_IO;
        goto done;
    }
    file = INVALID_HANDLE_VALUE;

    if (cancel && upd_cancel_signaled(cancel)) {
        result = IMGV_UPD_CANCELLED;
        goto done;
    }

    if (!MoveFileExW(part, dest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        result = IMGV_UPD_IO;
        goto done;
    }
    // The .part name no longer exists; MoveFileExW consumed it.
    part_created = false;
    result = IMGV_UPD_OK;

done:
    if (file != INVALID_HANDLE_VALUE) (void)CloseHandle(file);
    if (part_created && part) {
        (void)DeleteFileW(part);
    }
    if (hash) (void)BCryptDestroyHash(hash);
    if (hash_obj) free(hash_obj);
    if (alg) (void)BCryptCloseAlgorithmProvider(alg, 0u);
    if (part) free(part);
    if (dest) free(dest);
    return (int32_t)result;
}

// ---------------------------------------------------------------------------------------------
// Local system helpers.
// ---------------------------------------------------------------------------------------------

int32_t imgv_upd_local_appdata(uint8_t *out_buf, size_t cap, uint64_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!out_buf || !out_len || cap == 0u) return IMGV_UPD_INVALID;
    int result = IMGV_UPD_IO;
    PWSTR path = NULL;
    HRESULT hr = SHGetKnownFolderPath(&FOLDERID_LocalAppData, KF_FLAG_DEFAULT, NULL, &path);
    if (SUCCEEDED(hr) && path) {
        uint8_t *utf8 = NULL;
        size_t n = 0u;
        if (upd_wide_to_utf8_alloc(path, wcslen(path), &utf8, &n)) {
            result = upd_copy_out(utf8, n, out_buf, cap, out_len);
            free(utf8);
        }
        CoTaskMemFree(path);
        return (int32_t)result;
    }
    if (path) CoTaskMemFree(path);

    // Fallback when the known-folder lookup is unavailable.
    DWORD need = GetEnvironmentVariableW(L"LOCALAPPDATA", NULL, 0u);
    if (need == 0u) return IMGV_UPD_IO;
    wchar_t *env = (wchar_t *)calloc((size_t)need + 1u, sizeof(wchar_t));
    if (!env) return IMGV_UPD_IO;
    DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", env, need + 1u);
    if (got > 0u && got < need + 1u) {
        uint8_t *utf8 = NULL;
        size_t n = 0u;
        if (upd_wide_to_utf8_alloc(env, (size_t)got, &utf8, &n)) {
            result = upd_copy_out(utf8, n, out_buf, cap, out_len);
            free(utf8);
        }
    }
    free(env);
    return (int32_t)result;
}

int32_t imgv_upd_exe_path(uint8_t *out_buf, size_t cap, uint64_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!out_buf || !out_len || cap == 0u) return IMGV_UPD_INVALID;
    wchar_t *self = NULL;
    size_t self_len = 0u;
    if (!upd_get_module_path_wide(&self, &self_len)) return IMGV_UPD_IO;
    uint8_t *utf8 = NULL;
    size_t n = 0u;
    bool ok = upd_wide_to_utf8_alloc(self, self_len, &utf8, &n);
    free(self);
    if (!ok) return IMGV_UPD_IO;
    int rc = upd_copy_out(utf8, n, out_buf, cap, out_len);
    free(utf8);
    return (int32_t)rc;
}

int32_t imgv_upd_full_path(const uint8_t *in, size_t in_len, uint8_t *out_buf, size_t cap, uint64_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!out_buf || !out_len || cap == 0u) return IMGV_UPD_INVALID;
    wchar_t *win = NULL;
    int rc = upd_path_utf8_to_wide(in, in_len, &win);
    if (rc != IMGV_UPD_OK) return (int32_t)rc;
    wchar_t *full = NULL;
    rc = upd_get_full_path_wide(win, &full);
    free(win);
    if (rc != IMGV_UPD_OK) return (int32_t)rc;
    uint8_t *utf8 = NULL;
    size_t n = 0u;
    bool ok = upd_wide_to_utf8_alloc(full, wcslen(full), &utf8, &n);
    free(full);
    if (!ok) return IMGV_UPD_IO;
    rc = upd_copy_out(utf8, n, out_buf, cap, out_len);
    free(utf8);
    return (int32_t)rc;
}

uint32_t imgv_upd_pid(void) {
    return (uint32_t)GetCurrentProcessId();
}

// ---------------------------------------------------------------------------------------------
// Process spawn (Windows argv quoting), wait, stage, replace.
// ---------------------------------------------------------------------------------------------

static bool upd_append_wchar(wchar_t **buf, size_t *len, size_t *cap, wchar_t c) {
    if (*len + 1u >= *cap) {
        size_t next = *cap * 2u;
        if (next > UPD_MAX_WIDE_PATH + 1u) next = UPD_MAX_WIDE_PATH + 1u;
        if (*len + 2u > next) return false;
        wchar_t *nb = (wchar_t *)realloc(*buf, next * sizeof(wchar_t));
        if (!nb) return false;
        *buf = nb;
        *cap = next;
    }
    (*buf)[(*len)++] = c;
    return true;
}

static bool upd_append_quoted_arg(wchar_t **buf, size_t *len, size_t *cap, const wchar_t *arg) {
    bool need_quote = *arg == L'\0';
    if (!need_quote) {
        for (const wchar_t *p = arg; *p; p++) {
            if (*p == L' ' || *p == L'\t' || *p == L'\n' || *p == L'\r' || *p == L'\v' || *p == L'"') {
                need_quote = true;
                break;
            }
        }
    }
    if (need_quote && !upd_append_wchar(buf, len, cap, L'"')) return false;
    const wchar_t *p = arg;
    while (*p) {
        size_t backslashes = 0u;
        while (*p == L'\\') {
            backslashes++;
            p++;
        }
        if (*p == L'\0') {
            size_t n = need_quote ? backslashes * 2u : backslashes;
            for (size_t i = 0u; i < n; i++) {
                if (!upd_append_wchar(buf, len, cap, L'\\')) return false;
            }
            break;
        }
        if (*p == L'"') {
            size_t n = backslashes * 2u + 1u;
            for (size_t i = 0u; i < n; i++) {
                if (!upd_append_wchar(buf, len, cap, L'\\')) return false;
            }
            if (!upd_append_wchar(buf, len, cap, L'"')) return false;
            p++;
        } else {
            for (size_t i = 0u; i < backslashes; i++) {
                if (!upd_append_wchar(buf, len, cap, L'\\')) return false;
            }
            if (!upd_append_wchar(buf, len, cap, *p)) return false;
            p++;
        }
    }
    if (need_quote && !upd_append_wchar(buf, len, cap, L'"')) return false;
    return true;
}

int32_t imgv_upd_spawn(const uint8_t *exe, size_t exe_len, const uint8_t *args, size_t args_len, uint32_t detach) {
    if (!exe || exe_len == 0u || (!args && args_len > 0u)) return IMGV_UPD_INVALID;
    if (args_len > UPD_MAX_ARGS_BYTES) return IMGV_UPD_INVALID;
    wchar_t *wexe = NULL;
    int rc = upd_path_utf8_to_wide(exe, exe_len, &wexe);
    if (rc != IMGV_UPD_OK) return (int32_t)rc;

    size_t cap = 1024u;
    wchar_t *cmd = (wchar_t *)malloc(cap * sizeof(wchar_t));
    if (!cmd) {
        free(wexe);
        return IMGV_UPD_IO;
    }
    size_t len = 0u;
    bool ok = upd_append_quoted_arg(&cmd, &len, &cap, wexe);
    if (ok && args_len > 0u) {
        if (args[args_len - 1u] != 0u) {
            ok = false;
        } else {
            size_t pos = 0u;
            while (ok && pos < args_len) {
                const uint8_t *nul = (const uint8_t *)memchr(args + pos, 0, args_len - pos);
                if (!nul) {
                    ok = false;
                    break;
                }
                size_t alen = (size_t)(nul - (args + pos));
                if (alen > UPD_MAX_INPUT_BYTES) {
                    ok = false;
                    break;
                }
                wchar_t *warg = NULL;
                size_t wlen = 0u;
                if (!upd_utf8_to_wide_n(args + pos, alen, &warg, &wlen)) {
                    ok = false;
                    break;
                }
                if (wlen > UPD_MAX_WIDE_PATH) {
                    free(warg);
                    ok = false;
                    break;
                }
                if (!upd_append_wchar(&cmd, &len, &cap, L' ')) ok = false;
                if (ok && !upd_append_quoted_arg(&cmd, &len, &cap, warg)) ok = false;
                free(warg);
                pos += alen + 1u;
            }
        }
    }
    if (!ok || len + 1u > UPD_MAX_WIDE_PATH) {
        free(cmd);
        free(wexe);
        return IMGV_UPD_INVALID;
    }
    cmd[len] = L'\0';

    int result = IMGV_UPD_IO;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    DWORD flags = detach != 0u ? (CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP) : 0u;
    if (CreateProcessW(wexe, cmd, NULL, NULL, FALSE, flags, NULL, NULL, &si, &pi)) {
        (void)CloseHandle(pi.hThread);
        (void)CloseHandle(pi.hProcess);
        result = IMGV_UPD_OK;
    }
    free(cmd);
    free(wexe);
    return (int32_t)result;
}

int32_t imgv_upd_wait_pid(uint32_t pid, uint64_t timeout_ms) {
    if (pid == 0u) return 2;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) {
        DWORD err = GetLastError();
        if (err == ERROR_INVALID_PARAMETER) return 0;
        return 2;
    }
    DWORD wait_ms = timeout_ms > 0xFFFFFFFEull ? 0xFFFFFFFEu : (DWORD)timeout_ms;
    DWORD r = WaitForSingleObject(h, wait_ms);
    (void)CloseHandle(h);
    if (r == WAIT_OBJECT_0) return 0;
    if (r == WAIT_TIMEOUT) return 1;
    return 2;
}

static DWORD upd_retry_sleep(ULONGLONG start, uint64_t timeout_ms) {
    ULONGLONG now = GetTickCount64();
    if (now < start || now - start >= timeout_ms) return 0u;
    ULONGLONG remain = timeout_ms - (now - start);
    return remain > 100ull ? 100u : (DWORD)remain;
}

int32_t imgv_upd_stage_self(const uint8_t *old_exe, size_t old_len, uint64_t timeout_ms) {
    wchar_t *self = NULL;
    size_t self_len = 0u;
    if (!upd_get_module_path_wide(&self, &self_len)) return IMGV_UPD_IO;
    wchar_t *old = NULL;
    int rc = upd_path_utf8_to_wide(old_exe, old_len, &old);
    if (rc != IMGV_UPD_OK) {
        free(self);
        return (int32_t)rc;
    }
    wchar_t *dest = NULL;
    rc = upd_append_wide_suffix(old, L".new", &dest);
    free(old);
    if (rc != IMGV_UPD_OK) {
        free(self);
        return (int32_t)rc;
    }

    int result = IMGV_UPD_IO;
    ULONGLONG start = GetTickCount64();
    for (;;) {
        if (CopyFileW(self, dest, FALSE)) {
            result = IMGV_UPD_OK;
            break;
        }
        DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) {
            break;
        }
        DWORD sleep_ms = upd_retry_sleep(start, timeout_ms);
        if (sleep_ms == 0u) break;
        Sleep(sleep_ms);
    }
    if (result != IMGV_UPD_OK) {
        (void)DeleteFileW(dest);
    }
    free(dest);
    free(self);
    return (int32_t)result;
}

int32_t imgv_upd_replace_exe(const uint8_t *old_exe, size_t old_len, uint64_t timeout_ms) {
    wchar_t *old = NULL;
    int rc = upd_path_utf8_to_wide(old_exe, old_len, &old);
    if (rc != IMGV_UPD_OK) return (int32_t)rc;
    wchar_t *src = NULL;
    rc = upd_append_wide_suffix(old, L".new", &src);
    if (rc != IMGV_UPD_OK) {
        free(old);
        return (int32_t)rc;
    }

    int result = IMGV_UPD_IO;
    ULONGLONG start = GetTickCount64();
    for (;;) {
        if (MoveFileExW(src, old, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            result = IMGV_UPD_OK;
            break;
        }
        DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) {
            break;
        }
        DWORD sleep_ms = upd_retry_sleep(start, timeout_ms);
        if (sleep_ms == 0u) break;
        Sleep(sleep_ms);
    }
    if (result != IMGV_UPD_OK) {
        (void)DeleteFileW(src);
    }
    free(src);
    free(old);
    return (int32_t)result;
}

// ---------------------------------------------------------------------------------------------
// Window placement helpers.
// ---------------------------------------------------------------------------------------------

typedef struct {
    DWORD pid;
    HWND found;
} UpdFindWindowCtx;

static BOOL CALLBACK upd_find_own_window(HWND hwnd, LPARAM lp) {
    UpdFindWindowCtx *ctx = (UpdFindWindowCtx *)(uintptr_t)lp;
    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != NULL) return TRUE;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0) return TRUE;
    ctx->found = hwnd;
    return FALSE;
}

// `Runner.window_handle` is the UI host's opaque shell pointer, not a Win32 HWND. Accept a real
// HWND when given one (C harness/tests), otherwise resolve the process's visible top-level window.
static HWND upd_resolve_hwnd(uint64_t hwnd_value) {
    HWND direct = (HWND)(uintptr_t)hwnd_value;
    if (hwnd_value != 0u && IsWindow(direct)) return direct;
    UpdFindWindowCtx ctx;
    ctx.pid = GetCurrentProcessId();
    ctx.found = NULL;
    (void)EnumWindows(upd_find_own_window, (LPARAM)(uintptr_t)&ctx);
    return ctx.found;
}

int32_t imgv_upd_window_placement_get(
    uint64_t hwnd_value,
    int32_t *out_x, int32_t *out_y, int32_t *out_w, int32_t *out_h, uint32_t *out_max
) {
    if (out_x) *out_x = 0;
    if (out_y) *out_y = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_max) *out_max = 0u;
    if (hwnd_value == 0u || !out_x || !out_y || !out_w || !out_h || !out_max) return IMGV_UPD_INVALID;
    HWND hwnd = upd_resolve_hwnd(hwnd_value);
    if (hwnd == NULL) return IMGV_UPD_NETWORK;
    WINDOWPLACEMENT wp;
    memset(&wp, 0, sizeof(wp));
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) return IMGV_UPD_NETWORK;
    LONG left = wp.rcNormalPosition.left;
    LONG top = wp.rcNormalPosition.top;
    LONG right = wp.rcNormalPosition.right;
    LONG bottom = wp.rcNormalPosition.bottom;
    int64_t width64 = (int64_t)right - (int64_t)left;
    int64_t height64 = (int64_t)bottom - (int64_t)top;
    if (width64 <= 0 || height64 <= 0 || width64 > INT32_MAX || height64 > INT32_MAX) {
        return IMGV_UPD_NETWORK;
    }
    bool maximized = wp.showCmd == SW_SHOWMAXIMIZED
        || (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED) != 0u);
    *out_x = (int32_t)left;
    *out_y = (int32_t)top;
    *out_w = (int32_t)width64;
    *out_h = (int32_t)height64;
    *out_max = maximized ? 1u : 0u;
    return IMGV_UPD_OK;
}

int32_t imgv_upd_window_placement_apply(
    uint64_t hwnd_value,
    int32_t x, int32_t y, int32_t w, int32_t h, uint32_t max
) {
    if (hwnd_value == 0u || w <= 0 || h <= 0) return IMGV_UPD_INVALID;
    int64_t right = (int64_t)x + (int64_t)w;
    int64_t bottom = (int64_t)y + (int64_t)h;
    if (right > INT32_MAX || bottom > INT32_MAX || right < INT32_MIN || bottom < INT32_MIN) {
        return IMGV_UPD_INVALID;
    }
    HWND hwnd = upd_resolve_hwnd(hwnd_value);
    if (hwnd == NULL) return IMGV_UPD_NETWORK;
    WINDOWPLACEMENT wp;
    memset(&wp, 0, sizeof(wp));
    wp.length = sizeof(wp);
    wp.flags = 0u;
    wp.showCmd = max != 0u ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    wp.ptMinPosition.x = 0;
    wp.ptMinPosition.y = 0;
    wp.ptMaxPosition.x = 0;
    wp.ptMaxPosition.y = 0;
    wp.rcNormalPosition.left = x;
    wp.rcNormalPosition.top = y;
    wp.rcNormalPosition.right = (LONG)right;
    wp.rcNormalPosition.bottom = (LONG)bottom;
    if (!SetWindowPlacement(hwnd, &wp)) return IMGV_UPD_NETWORK;
    return IMGV_UPD_OK;
}

// ---------------------------------------------------------------------------------------------
// Helper error dialog.
// ---------------------------------------------------------------------------------------------

static bool upd_valid_page_url(const uint8_t *s, size_t len) {
    static const char origin[] = "https://github.com";
    const size_t origin_len = sizeof(origin) - 1u;
    if (!s || len <= origin_len + 1u || len > 4096u) return false;
    for (size_t i = 0u; i < len; i++) {
        uint8_t c = s[i];
        if (c <= 0x20u || c >= 0x7fu || c == '\\' || c == '?' || c == '#' || c == '%') return false;
    }
    if (memcmp(s, origin, origin_len) != 0) return false;
    const uint8_t *path = s + origin_len;
    const size_t path_len = len - origin_len;
    if (path_len < 2u || path[0] != '/') return false;
    // Expect /<owner>/<repo>/releases/<...> with no empty, "." or ".." segments.
    size_t seg = 0u;
    size_t seg_start = 1u;
    bool has_release_tail = false;
    for (size_t i = 1u; i <= path_len; i++) {
        if (i == path_len || path[i] == '/') {
            size_t n = i - seg_start;
            if (n == 0u) return false;
            if (n == 1u && path[seg_start] == '.') return false;
            if (n == 2u && path[seg_start] == '.' && path[seg_start + 1u] == '.') return false;
            if (seg == 2u) {
                if (n != 8u || memcmp(path + seg_start, "releases", 8u) != 0) return false;
            }
            if (seg >= 3u) has_release_tail = true;
            if (i == path_len) break;
            seg++;
            seg_start = i + 1u;
        }
    }
    return seg >= 3u && has_release_tail;
}

int32_t imgv_upd_error(const uint8_t *text, size_t text_len, const uint8_t *page_url, size_t page_len) {
    if (!text || text_len == 0u || text_len > UPD_MAX_INPUT_BYTES) return IMGV_UPD_INVALID;
    if (page_len > 0u && !page_url) return IMGV_UPD_INVALID;
    wchar_t *wtext = NULL;
    size_t wtext_len = 0u;
    if (!upd_utf8_to_wide_n(text, text_len, &wtext, &wtext_len)) return IMGV_UPD_INVALID;
    int answer = MessageBoxW(
        NULL, wtext, L"imgv updater", MB_YESNO | MB_ICONWARNING | MB_SETFOREGROUND
    );
    free(wtext);
    if (answer == 0) return IMGV_UPD_NETWORK;
    if (answer == IDYES && page_url && page_len > 0u && upd_valid_page_url(page_url, page_len)) {
        wchar_t *wurl = NULL;
        size_t wurl_len = 0u;
        if (upd_utf8_to_wide_n(page_url, page_len, &wurl, &wurl_len)) {
            HINSTANCE h = ShellExecuteW(NULL, L"open", wurl, NULL, NULL, SW_SHOWNORMAL);
            (void)h;
            free(wurl);
        }
    }
    return IMGV_UPD_OK;
}
