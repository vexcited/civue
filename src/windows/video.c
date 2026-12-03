#include "win.h"

#include <civue/gfx.h>
#include <civue/video.h>
#include <civue/window.h>

#include <math.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <oleauto.h>
#include <stdatomic.h>
#include <stddefer.h>
#include <wincodec.h>

// winbase's macro of windows 3, which takes the engine's call.
#undef GetCurrentTime

// while loading or seeking, how often to look again.
constexpr f64 POLL_SECONDS = 0.05;
// a frame is asked for this long after a change while paused, for the
// picture of a seek to arrive.
constexpr f64 SETTLE_SECONDS = 0.5;

static void release(void *p) {
  if (p) {
    IUnknown_Release((IUnknown *)p);
  }
}

/* ========================================================================== */
/* media foundation's engine plays the video and its sound, in the mode where */
/* the app asks it for each picture: drawn into a bitmap of wic's, on the     */
/* cpu like the rest of the window. what it has to say comes on its own       */
/* threads, which keep it for the main one and wake the window.               */
/* ========================================================================== */

typedef struct {
  // first, where com finds its calls.
  const IMFMediaEngineNotifyVtbl *calls;
  atomic_uint refs;
  // waits for data while it plays.
  atomic_bool waiting;
  atomic_bool failed;
  // why, an error of MF_MEDIA_ENGINE_ERR and its hresult.
  atomic_uint error, status;
} Notify;

static HRESULT STDMETHODCALLTYPE notify_query(IMFMediaEngineNotify *self,
                                              REFIID iid, void **out) {
  if (IsEqualIID(iid, &IID_IUnknown) ||
      IsEqualIID(iid, &IID_IMFMediaEngineNotify)) {
    IMFMediaEngineNotify_AddRef(self);
    *out = self;
    return S_OK;
  }

  *out = nullptr;
  return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE notify_keep(IMFMediaEngineNotify *self) {
  return atomic_fetch_add(&((Notify *)self)->refs, 1) + 1;
}

static ULONG STDMETHODCALLTYPE notify_drop(IMFMediaEngineNotify *self) {
  u32 left = atomic_fetch_sub(&((Notify *)self)->refs, 1) - 1;

  if (left == 0) {
    free(self);
  }

  return left;
}

static HRESULT STDMETHODCALLTYPE notify_event(IMFMediaEngineNotify *self,
                                              DWORD event, DWORD_PTR param,
                                              DWORD status) {
  Notify *n = (Notify *)self;

  switch (event) {
    case MF_MEDIA_ENGINE_EVENT_WAITING:
      atomic_store(&n->waiting, true);
      break;
    case MF_MEDIA_ENGINE_EVENT_PLAYING:
    case MF_MEDIA_ENGINE_EVENT_PAUSE:
    case MF_MEDIA_ENGINE_EVENT_SEEKED:
    case MF_MEDIA_ENGINE_EVENT_ENDED:
      atomic_store(&n->waiting, false);
      break;
    case MF_MEDIA_ENGINE_EVENT_ERROR:
      atomic_store(&n->error, (u32)param);
      atomic_store(&n->status, status);
      atomic_store(&n->failed, true);
      break;
    default:
      break;
  }

  civue_window_wake();
  return S_OK;
}

static const IMFMediaEngineNotifyVtbl notify_calls = {
  notify_query,
  notify_keep,
  notify_drop,
  notify_event,
};

/* ========================================================================== */
/* the app's own bytes, when its source takes the url: a byte stream of       */
/* media foundation's over them, which the engine calls on its threads. its   */
/* reads wait on the network, so they run on a queue of civue's own.         */
/* ========================================================================== */

typedef struct {
  // first, where com finds its calls, then those of the other interfaces it
  // answers to.
  const IMFByteStreamVtbl *calls;
  const IMFAttributesVtbl *attributes_calls;
  // what reads in the background, never handed out by a query.
  const IMFAsyncCallbackVtbl *worker_calls;
  atomic_uint refs;
  civue_video_source source;
  void *file;
  // what the attributes keep, the type in it once `describe` said it.
  IMFAttributes *store;
  INIT_ONCE once;
  bool known;
  // `describe` returned, on the thread that asks it ahead.
  atomic_bool ready;
  u64 size;
  SRWLOCK lock;
  // where the next read starts, and how many times it moved, for a read
  // that ends to know whether it moved meanwhile.
  u64 position, moves;
} Stream;

// a read in the background, the object of its result.
typedef struct {
  const IUnknownVtbl *calls;
  atomic_uint refs;
  u8 *out;
  ULONG len, got;
  u64 at, moves;
} Read;

static Stream *of_attributes(IMFAttributes *a) {
  return (Stream *)((char *)a - offsetof(Stream, attributes_calls));
}

static Stream *of_worker(IMFAsyncCallback *w) {
  return (Stream *)((char *)w - offsetof(Stream, worker_calls));
}

static BOOL CALLBACK describe_once(INIT_ONCE *, void *param, void **) {
  Stream *s = param;
  char type[CIVUE_VIDEO_TYPE_MAX] = {};

  s->known = s->source.describe(s->source.ctx, s->file, &s->size, type);
  type[CIVUE_VIDEO_TYPE_MAX - 1] = 0;

  if (s->known && type[0]) {
    wchar_t *wide = civue__wide(type, -1);

    IMFAttributes_SetString(s->store, &MF_BYTESTREAM_CONTENT_TYPE, wide);
    free(wide);
  }

  return TRUE;
}

// waits once for the length and the type, which every later call keeps.
static bool described(Stream *s) {
  InitOnceExecuteOnce(&s->once, describe_once, s, nullptr);
  return s->known;
}

static DWORD WINAPI describe_ahead(void *param) {
  Stream *s = param;

  described(s);
  atomic_store(&s->ready, true);
  civue_window_wake();
  IMFByteStream_Release((IMFByteStream *)s);
  return 0;
}

// the length and the type asked on a thread of their own, false when it could
// not start.
static bool describe_later(Stream *s) {
  IMFByteStream_AddRef((IMFByteStream *)s);
  HANDLE thread = CreateThread(nullptr, 0, describe_ahead, s, 0, nullptr);

  if (!thread) {
    IMFByteStream_Release((IMFByteStream *)s);
    return false;
  }

  CloseHandle(thread);
  return true;
}

// where a read of `len` starts. the position goes past all of them, for a
// read that follows before this one ends.
static u64 read_start(Stream *s, ULONG len, u64 *moves) {
  AcquireSRWLockExclusive(&s->lock);

  u64 at = s->position;

  s->position += len;
  *moves = ++s->moves;
  ReleaseSRWLockExclusive(&s->lock);
  return at;
}

// a read that got fewer puts the position after them, unless it moved since.
static void read_done(Stream *s, u64 at, u64 moves, ULONG got) {
  AcquireSRWLockExclusive(&s->lock);

  if (s->moves == moves) {
    s->position = at + got;
  }

  ReleaseSRWLockExclusive(&s->lock);
}

// waits for the `len` bytes at `at`, fewer only at the end.
static HRESULT fill(Stream *s, u64 at, u8 *out, ULONG len, ULONG *got) {
  *got = 0;

  while (*got < len) {
    i64 n =
      s->source.read(s->source.ctx, s->file, at + *got, out + *got, len - *got);

    if (n < 0) {
      return E_FAIL;
    }

    if (n == 0) {
      break;
    }

    *got += (ULONG)MIN((u64)n, (u64)(len - *got));
  }

  return S_OK;
}

static HRESULT STDMETHODCALLTYPE read_query(IUnknown *self, REFIID iid,
                                            void **out) {
  if (IsEqualIID(iid, &IID_IUnknown)) {
    IUnknown_AddRef(self);
    *out = self;
    return S_OK;
  }

  *out = nullptr;
  return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE read_keep(IUnknown *self) {
  return atomic_fetch_add(&((Read *)self)->refs, 1) + 1;
}

static ULONG STDMETHODCALLTYPE read_drop(IUnknown *self) {
  u32 left = atomic_fetch_sub(&((Read *)self)->refs, 1) - 1;

  if (left == 0) {
    free(self);
  }

  return left;
}

static const IUnknownVtbl read_calls = {
  read_query,
  read_keep,
  read_drop,
};

static HRESULT STDMETHODCALLTYPE stream_query(IMFByteStream *self, REFIID iid,
                                              void **out) {
  Stream *s = (Stream *)self;

  if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IMFByteStream)) {
    *out = self;
  }
  else if (IsEqualIID(iid, &IID_IMFAttributes)) {
    *out = &s->attributes_calls;
  }
  else {
    *out = nullptr;
    return E_NOINTERFACE;
  }

  IMFByteStream_AddRef(self);
  return S_OK;
}

static ULONG STDMETHODCALLTYPE stream_keep(IMFByteStream *self) {
  return atomic_fetch_add(&((Stream *)self)->refs, 1) + 1;
}

static ULONG STDMETHODCALLTYPE stream_drop(IMFByteStream *self) {
  Stream *s = (Stream *)self;
  u32 left = atomic_fetch_sub(&s->refs, 1) - 1;

  // media foundation may let go of it after the video, on a thread of its own.
  if (left == 0) {
    s->source.close(s->source.ctx, s->file);
    release(s->store);
    free(s);
  }

  return left;
}

// known without `describe`, which waits.
static HRESULT STDMETHODCALLTYPE stream_capabilities(IMFByteStream *,
                                                     DWORD *out) {
  if (!out) {
    return E_POINTER;
  }

  *out = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE |
         MFBYTESTREAM_IS_REMOTE;
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_length(IMFByteStream *self,
                                               QWORD *out) {
  Stream *s = (Stream *)self;

  if (!out) {
    return E_POINTER;
  }

  if (!described(s)) {
    return E_FAIL;
  }

  *out = s->size;
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_set_length(IMFByteStream *, QWORD) {
  return E_ACCESSDENIED;
}

static HRESULT STDMETHODCALLTYPE stream_position(IMFByteStream *self,
                                                 QWORD *out) {
  Stream *s = (Stream *)self;

  if (!out) {
    return E_POINTER;
  }

  AcquireSRWLockShared(&s->lock);
  *out = s->position;
  ReleaseSRWLockShared(&s->lock);
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_set_position(IMFByteStream *self,
                                                     QWORD to) {
  Stream *s = (Stream *)self;

  AcquireSRWLockExclusive(&s->lock);
  s->position = to;
  s->moves++;
  ReleaseSRWLockExclusive(&s->lock);
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_ended(IMFByteStream *self,
                                              WINBOOL *out) {
  Stream *s = (Stream *)self;

  if (!out) {
    return E_POINTER;
  }

  if (!described(s)) {
    return E_FAIL;
  }

  AcquireSRWLockShared(&s->lock);
  *out = s->position >= s->size;
  ReleaseSRWLockShared(&s->lock);
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_read(IMFByteStream *self, BYTE *out,
                                             ULONG len, ULONG *got) {
  Stream *s = (Stream *)self;
  u64 moves;

  if (!got || (!out && len)) {
    return E_POINTER;
  }

  u64 at = read_start(s, len, &moves);
  HRESULT hr = fill(s, at, out, len, got);

  read_done(s, at, moves, *got);
  return hr;
}

static DWORD read_queue = MFASYNC_CALLBACK_QUEUE_LONG_FUNCTION;

static BOOL CALLBACK make_read_queue(INIT_ONCE *, void *, void **) {
  DWORD queue;

  if (SUCCEEDED(MFAllocateWorkQueueEx(MF_MULTITHREADED_WORKQUEUE, &queue))) {
    read_queue = queue;
  }

  return TRUE;
}

static HRESULT STDMETHODCALLTYPE stream_begin_read(IMFByteStream *self,
                                                   BYTE *out, ULONG len,
                                                   IMFAsyncCallback *callback,
                                                   IUnknown *state) {
  Stream *s = (Stream *)self;

  if (!callback || (!out && len)) {
    return E_POINTER;
  }

  Read *r = calloc(1, sizeof *r);

  if (!r) {
    return E_OUTOFMEMORY;
  }

  IMFAsyncResult *result = nullptr;
  defer release(result);

  r->calls = &read_calls;
  atomic_init(&r->refs, 1);
  r->out = out;
  r->len = len;
  r->at = read_start(s, len, &r->moves);

  // the work item keeps the stream, and the result keeps the read.
  HRESULT hr = MFCreateAsyncResult((IUnknown *)r, callback, state, &result);

  // reads waiting on the network would hold media foundation's own work on
  // a queue it shares.
  static INIT_ONCE queue_once = INIT_ONCE_STATIC_INIT;

  InitOnceExecuteOnce(&queue_once, make_read_queue, nullptr, nullptr);

  if (SUCCEEDED(hr)) {
    hr = MFPutWorkItem(read_queue, (IMFAsyncCallback *)&s->worker_calls,
                       (IUnknown *)result);
  }

  if (FAILED(hr)) {
    read_done(s, r->at, r->moves, 0);
  }

  release(r);
  return hr;
}

static HRESULT STDMETHODCALLTYPE stream_end_read(IMFByteStream *,
                                                 IMFAsyncResult *result,
                                                 ULONG *got) {
  IUnknown *object = nullptr;
  defer release(object);

  if (!result || !got) {
    return E_POINTER;
  }

  if (FAILED(IMFAsyncResult_GetObject(result, &object)) ||
      object->lpVtbl != (IUnknownVtbl *)&read_calls) {
    return E_INVALIDARG;
  }

  *got = ((Read *)object)->got;
  return IMFAsyncResult_GetStatus(result);
}

static HRESULT STDMETHODCALLTYPE stream_write(IMFByteStream *, const BYTE *,
                                              ULONG, ULONG *) {
  return E_ACCESSDENIED;
}

static HRESULT STDMETHODCALLTYPE stream_begin_write(IMFByteStream *,
                                                    const BYTE *, ULONG,
                                                    IMFAsyncCallback *,
                                                    IUnknown *) {
  return E_ACCESSDENIED;
}

static HRESULT STDMETHODCALLTYPE stream_end_write(IMFByteStream *,
                                                  IMFAsyncResult *, ULONG *) {
  return E_ACCESSDENIED;
}

static HRESULT STDMETHODCALLTYPE stream_seek(IMFByteStream *self,
                                             MFBYTESTREAM_SEEK_ORIGIN origin,
                                             LONGLONG by, DWORD, QWORD *out) {
  Stream *s = (Stream *)self;
  HRESULT hr = S_OK;

  AcquireSRWLockExclusive(&s->lock);

  u64 from = origin == msoCurrent ? s->position : 0;

  // never before the start.
  if (by < 0 && (u64)(-(by + 1)) >= from) {
    hr = E_INVALIDARG;
  }
  else {
    s->position = from + (u64)by;
    s->moves++;
  }

  if (out) {
    *out = s->position;
  }

  ReleaseSRWLockExclusive(&s->lock);
  return hr;
}

static HRESULT STDMETHODCALLTYPE stream_flush(IMFByteStream *) {
  return S_OK;
}

// the file closes with the last reference instead, which media foundation may
// hold past this.
static HRESULT STDMETHODCALLTYPE stream_close(IMFByteStream *) {
  return S_OK;
}

static const IMFByteStreamVtbl stream_calls = {
  stream_query,  stream_keep,        stream_drop,       stream_capabilities,
  stream_length, stream_set_length,  stream_position,   stream_set_position,
  stream_ended,  stream_read,        stream_begin_read, stream_end_read,
  stream_write,  stream_begin_write, stream_end_write,  stream_seek,
  stream_flush,  stream_close,
};

static HRESULT STDMETHODCALLTYPE attributes_query(IMFAttributes *self,
                                                  REFIID iid, void **out) {
  return stream_query((IMFByteStream *)of_attributes(self), iid, out);
}

static ULONG STDMETHODCALLTYPE attributes_keep(IMFAttributes *self) {
  return stream_keep((IMFByteStream *)of_attributes(self));
}

static ULONG STDMETHODCALLTYPE attributes_drop(IMFAttributes *self) {
  return stream_drop((IMFByteStream *)of_attributes(self));
}

// the store, once `describe` put the type in it.
static IMFAttributes *store_of(IMFAttributes *self) {
  Stream *s = of_attributes(self);

  described(s);
  return s->store;
}

#define ARGS(...) __VA_ARGS__
#define FORWARD(name, args, ...)                               \
  static HRESULT STDMETHODCALLTYPE attributes_##name(          \
    IMFAttributes *self __VA_OPT__(, __VA_ARGS__)) {           \
    IMFAttributes *store = store_of(self);                     \
                                                               \
    return store->lpVtbl->name(store __VA_OPT__(, ARGS args)); \
  }

FORWARD(GetItem, (key, value), REFGUID key, PROPVARIANT *value)
FORWARD(GetItemType, (key, t), REFGUID key, MF_ATTRIBUTE_TYPE *t)
FORWARD(CompareItem, (key, value, out), REFGUID key, REFPROPVARIANT value,
        WINBOOL *out)
FORWARD(Compare, (theirs, match, out), IMFAttributes *theirs,
        MF_ATTRIBUTES_MATCH_TYPE match, WINBOOL *out)
FORWARD(GetUINT32, (key, out), REFGUID key, UINT32 *out)
FORWARD(GetUINT64, (key, out), REFGUID key, UINT64 *out)
FORWARD(GetDouble, (key, out), REFGUID key, double *out)
FORWARD(GetGUID, (key, out), REFGUID key, GUID *out)
FORWARD(GetStringLength, (key, out), REFGUID key, UINT32 *out)
FORWARD(GetString, (key, out, size, len), REFGUID key, LPWSTR out, UINT32 size,
        UINT32 *len)
FORWARD(GetAllocatedString, (key, out, len), REFGUID key, LPWSTR *out,
        UINT32 *len)
FORWARD(GetBlobSize, (key, out), REFGUID key, UINT32 *out)
FORWARD(GetBlob, (key, out, size, len), REFGUID key, UINT8 *out, UINT32 size,
        UINT32 *len)
FORWARD(GetAllocatedBlob, (key, out, len), REFGUID key, UINT8 **out,
        UINT32 *len)
FORWARD(GetUnknown, (key, iid, out), REFGUID key, REFIID iid, LPVOID *out)
FORWARD(SetItem, (key, value), REFGUID key, REFPROPVARIANT value)
FORWARD(DeleteItem, (key), REFGUID key)
FORWARD(DeleteAllItems, ())
FORWARD(SetUINT32, (key, value), REFGUID key, UINT32 value)
FORWARD(SetUINT64, (key, value), REFGUID key, UINT64 value)
FORWARD(SetDouble, (key, value), REFGUID key, double value)
FORWARD(SetGUID, (key, value), REFGUID key, REFGUID value)
FORWARD(SetString, (key, value), REFGUID key, LPCWSTR value)
FORWARD(SetBlob, (key, value, size), REFGUID key, const UINT8 *value,
        UINT32 size)
FORWARD(SetUnknown, (key, value), REFGUID key, IUnknown *value)
FORWARD(LockStore, ())
FORWARD(UnlockStore, ())
FORWARD(GetCount, (out), UINT32 *out)
FORWARD(GetItemByIndex, (i, key, value), UINT32 i, GUID *key,
        PROPVARIANT *value)
FORWARD(CopyAllItems, (to), IMFAttributes *to)

#undef FORWARD
#undef ARGS

static const IMFAttributesVtbl attributes_calls = {
  attributes_query,
  attributes_keep,
  attributes_drop,
  attributes_GetItem,
  attributes_GetItemType,
  attributes_CompareItem,
  attributes_Compare,
  attributes_GetUINT32,
  attributes_GetUINT64,
  attributes_GetDouble,
  attributes_GetGUID,
  attributes_GetStringLength,
  attributes_GetString,
  attributes_GetAllocatedString,
  attributes_GetBlobSize,
  attributes_GetBlob,
  attributes_GetAllocatedBlob,
  attributes_GetUnknown,
  attributes_SetItem,
  attributes_DeleteItem,
  attributes_DeleteAllItems,
  attributes_SetUINT32,
  attributes_SetUINT64,
  attributes_SetDouble,
  attributes_SetGUID,
  attributes_SetString,
  attributes_SetBlob,
  attributes_SetUnknown,
  attributes_LockStore,
  attributes_UnlockStore,
  attributes_GetCount,
  attributes_GetItemByIndex,
  attributes_CopyAllItems,
};

static HRESULT STDMETHODCALLTYPE worker_query(IMFAsyncCallback *self,
                                              REFIID iid, void **out) {
  if (IsEqualIID(iid, &IID_IUnknown) ||
      IsEqualIID(iid, &IID_IMFAsyncCallback)) {
    IMFAsyncCallback_AddRef(self);
    *out = self;
    return S_OK;
  }

  *out = nullptr;
  return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE worker_keep(IMFAsyncCallback *self) {
  return stream_keep((IMFByteStream *)of_worker(self));
}

static ULONG STDMETHODCALLTYPE worker_drop(IMFAsyncCallback *self) {
  return stream_drop((IMFByteStream *)of_worker(self));
}

static HRESULT STDMETHODCALLTYPE worker_parameters(IMFAsyncCallback *, DWORD *,
                                                   DWORD *) {
  return E_NOTIMPL;
}

// a read begun, waited for here and handed to whom asked for it.
static HRESULT STDMETHODCALLTYPE worker_invoke(IMFAsyncCallback *self,
                                               IMFAsyncResult *work) {
  Stream *s = of_worker(self);
  IUnknown *state = nullptr, *object = nullptr;
  IMFAsyncResult *result = nullptr;
  defer release(state);
  defer release(result);
  defer release(object);

  if (FAILED(IMFAsyncResult_GetState(work, &state)) ||
      FAILED(IUnknown_QueryInterface(state, &IID_IMFAsyncResult,
                                     (void **)&result))) {
    return S_OK;
  }

  HRESULT hr = IMFAsyncResult_GetObject(result, &object);

  if (SUCCEEDED(hr)) {
    Read *r = (Read *)object;

    hr = fill(s, r->at, r->out, r->len, &r->got);
    read_done(s, r->at, r->moves, r->got);
  }

  IMFAsyncResult_SetStatus(result, hr);
  MFInvokeCallback(result);
  return S_OK;
}

static const IMFAsyncCallbackVtbl worker_calls = {
  worker_query, worker_keep, worker_drop, worker_parameters, worker_invoke,
};

// a stream over `file`, which it closes with its last reference, or at once
// when it cannot be made.
static Stream *stream_new(const civue_video_source *source, void *file) {
  Stream *s = calloc(1, sizeof *s);

  if (!s || FAILED(MFCreateAttributes(&s->store, 1))) {
    free(s);
    source->close(source->ctx, file);
    return nullptr;
  }

  s->calls = &stream_calls;
  s->attributes_calls = &attributes_calls;
  s->worker_calls = &worker_calls;
  atomic_init(&s->refs, 1);
  s->source = *source;
  s->file = file;
  InitOnceInitialize(&s->once);
  InitializeSRWLock(&s->lock);
  return s;
}

// the engine reads the stream, the url telling it the format.
static HRESULT play_stream(IMFMediaEngine *engine, Stream *s, BSTR url) {
  IMFMediaEngineEx *ex = nullptr;
  defer release(ex);

  if (!s) {
    return E_OUTOFMEMORY;
  }

  HRESULT hr =
    IMFMediaEngine_QueryInterface(engine, &IID_IMFMediaEngineEx, (void **)&ex);

  return SUCCEEDED(hr) ? IMFMediaEngineEx_SetSourceFromByteStream(
                           ex, (IMFByteStream *)s, url)
                       : hr;
}

struct civue_video {
  IMFMediaEngine *engine;
  Notify *notify;
  // the app's bytes the engine reads, null when it loads the url itself.
  Stream *stream;
  // the url the engine gets the stream with once it was described, which it
  // could wait for on the main thread otherwise.
  BSTR waiting_url;
  IWICImagingFactory *wic;
  // what the engine draws the picture into, of its size.
  IWICBitmap *bitmap;
  u32 width, height;
  u8 *pixels;
  bool loop, ended, wanted, logged;
  // the picture's frames a second, 0 until its stream says, -1 when it
  // says none.
  f64 fps;
  // until when a frame is asked for though it does not play.
  f64 settle_until;

  civue_gfx *gfx;
  civue_texture texture;
};

static void settle(civue_video *v) {
  v->settle_until = civue_now() + SETTLE_SECONDS;
  civue_window_wake();
}

civue_video *civue_video_new(const char *url, const civue_video_options *o) {
  if (!url) {
    return nullptr;
  }

  // media foundation is started by the first video and left on: stopping
  // it after the last one takes a fifth of a second.
  static bool started;

  civue__com_init();

  if (!started && FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
    return nullptr;
  }

  started = true;

  IMFMediaEngineClassFactory *factory = nullptr;
  IMFAttributes *attributes = nullptr;
  IWICImagingFactory *wic = nullptr;
  Notify *notify = calloc(1, sizeof *notify);
  IMFMediaEngine *engine = nullptr;
  defer release(factory);
  defer release(attributes);

  if (notify) {
    notify->calls = &notify_calls;
    atomic_init(&notify->refs, 1);
  }

  if (!notify ||
      FAILED(CoCreateInstance(&CLSID_WICImagingFactory, nullptr,
                              CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                              (void **)&wic)) ||
      FAILED(CoCreateInstance(
        &CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
        &IID_IMFMediaEngineClassFactory, (void **)&factory)) ||
      FAILED(MFCreateAttributes(&attributes, 2)) ||
      FAILED(IMFAttributes_SetUnknown(attributes, &MF_MEDIA_ENGINE_CALLBACK,
                                      (IUnknown *)notify)) ||
      FAILED(IMFAttributes_SetUINT32(attributes,
                                     &MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT,
                                     DXGI_FORMAT_B8G8R8A8_UNORM)) ||
      FAILED(IMFMediaEngineClassFactory_CreateInstance(factory, 0, attributes,
                                                       &engine))) {
    LOG("video: media foundation has no engine");
    release(notify);
    release(wic);
    return nullptr;
  }

  civue_video *v = own_new(sizeof(civue_video));

  v->engine = engine;
  v->notify = notify;
  v->wic = wic;
  v->loop = o && o->loop;
  v->wanted = o && o->autoplay;

  // the app reads the bytes itself when its source takes the url.
  void *file = o && o->source ? o->source->open(o->source->ctx, url) : nullptr;

  if (file) {
    v->stream = stream_new(o->source, file);
  }

  wchar_t *wide = civue__wide(url, -1);

  // with a stream, the url only tells the format by its extension, which a
  // query after it would hide.
  if (wide && v->stream) {
    wide[wcscspn(wide, L"?#")] = 0;
  }

  BSTR source = SysAllocString(wide);

  free(wide);
  IMFMediaEngine_SetPreload(engine, MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
  IMFMediaEngine_SetLoop(engine, v->loop);
  IMFMediaEngine_SetMuted(engine, o && o->muted);
  IMFMediaEngine_SetAutoPlay(engine, v->wanted);

  bool later = source && v->stream && describe_later(v->stream);
  // the engine takes its own copy of the url. a stream given now would wait
  // on the network on this thread.
  HRESULT hr = !source ? E_OUTOFMEMORY
               : later ? S_OK
               : file  ? E_FAIL
                       : IMFMediaEngine_SetSource(engine, source);

  if (FAILED(hr)) {
    atomic_store(&notify->failed, true);
  }

  if (later) {
    v->waiting_url = source;
  }
  else {
    SysFreeString(source);
  }

  return v;
}

void civue_video_free(civue_video *v) {
  if (!v) {
    return;
  }

  // a read that waits on the app would hold the engine's shutdown.
  if (v->stream) {
    v->stream->source.stop(v->stream->source.ctx, v->stream->file);
  }

  // its threads are stopped before what they call goes.
  IMFMediaEngine_Shutdown(v->engine);
  release(v->engine);
  release(v->stream);
  SysFreeString(v->waiting_url);
  release(v->notify);
  release(v->bitmap);
  release(v->wic);
  free(v->pixels);

  if (v->texture != 0 && v->gfx) {
    civue_gfx_free_texture(v->gfx, v->texture);
  }

  own_free(v);
}

// the picture due now as the texture, when the engine has a new one: an
// image of civue's own, as linux's are.
static void take_picture(civue_video *v) {
  LONGLONG pts;
  DWORD w = 0, h = 0, ax = 0, ay = 0;

  if (IMFMediaEngine_OnVideoStreamTick(v->engine, &pts) != S_OK ||
      FAILED(IMFMediaEngine_GetNativeVideoSize(v->engine, &w, &h)) || !w ||
      !h) {
    return;
  }

  // the ratio is the picture's: pixels that are not square are made so, as
  // wide as they are shown.
  if (SUCCEEDED(IMFMediaEngine_GetVideoAspectRatio(v->engine, &ax, &ay)) &&
      ax && ay) {
    w = (DWORD)MAX(((u64)h * ax + ay / 2) / ay, 1);
  }

  if ((u64)w * h > 64u << 20) {
    return;
  }

  if (!v->bitmap || v->width != w || v->height != h) {
    release(v->bitmap);
    v->bitmap = nullptr;
    free(v->pixels);
    v->pixels = malloc((usize)w * h * 4);

    if (!v->pixels || FAILED(IWICImagingFactory_CreateBitmap(
                        v->wic, w, h, &GUID_WICPixelFormat32bppBGRA,
                        WICBitmapCacheOnLoad, &v->bitmap))) {
      return;
    }

    v->width = w, v->height = h;
  }

  RECT to = {0, 0, (LONG)w, (LONG)h};
  MFARGB black = {0, 0, 0, 255};
  usize size = (usize)w * h * 4;

  if (FAILED(IMFMediaEngine_TransferVideoFrame(v->engine, (IUnknown *)v->bitmap,
                                               nullptr, &to, &black)) ||
      FAILED(IWICBitmap_CopyPixels(v->bitmap, nullptr, w * 4, (UINT)size,
                                   v->pixels))) {
    return;
  }

  // blue first from the engine, red first for civue, and opaque.
  for (usize i = 0; i < size; i += 4) {
    u8 b = v->pixels[i];

    v->pixels[i] = v->pixels[i + 2];
    v->pixels[i + 2] = b;
    v->pixels[i + 3] = 255;
  }

  if (v->texture != 0) {
    civue_gfx_free_texture(v->gfx, v->texture);
  }

  v->texture = civue_gfx_upload_image(v->gfx, w, h, v->pixels);
}

// the frames a second of its picture, 30 where its stream does not say.
static f64 frame_rate(civue_video *v) {
  if (v->fps != 0) {
    return v->fps > 0 ? v->fps : 30;
  }

  IMFMediaEngineEx *ex = nullptr;
  DWORD count = 0;

  if (SUCCEEDED(IMFMediaEngine_QueryInterface(v->engine, &IID_IMFMediaEngineEx,
                                              (void **)&ex)) &&
      SUCCEEDED(IMFMediaEngineEx_GetNumberOfStreams(ex, &count))) {
    v->fps = -1;

    for (DWORD i = 0; i < count && v->fps < 0; i++) {
      PROPVARIANT kind, rate;

      PropVariantInit(&kind);
      PropVariantInit(&rate);

      if (SUCCEEDED(IMFMediaEngineEx_GetStreamAttribute(
            ex, i, &MF_MT_MAJOR_TYPE, &kind)) &&
          kind.vt == VT_CLSID && IsEqualGUID(kind.puuid, &MFMediaType_Video) &&
          SUCCEEDED(IMFMediaEngineEx_GetStreamAttribute(
            ex, i, &MF_MT_FRAME_RATE, &rate)) &&
          rate.vt == VT_UI8) {
        u32 over = (u32)(rate.uhVal.QuadPart >> 32);
        u32 under = (u32)rate.uhVal.QuadPart;

        v->fps = over && under ? MIN((f64)over / under, 120.0) : -1;
      }

      PropVariantClear(&kind);
      PropVariantClear(&rate);
    }
  }

  release(ex);
  return v->fps > 0 ? v->fps : 30;
}

static f64 seconds(f64 s) {
  return isfinite(s) && s > 0 ? s : 0;
}

civue_video_info civue_video_frame(civue_ui *ui, civue_video *v) {
  if (!v) {
    return (civue_video_info){.state = CIVUE_VIDEO_FAILED};
  }

  if (ui->gfx && v->gfx != ui->gfx) {
    v->gfx = ui->gfx;
  }

  if (v->waiting_url && atomic_load(&v->stream->ready)) {
    if (!v->stream->known ||
        FAILED(play_stream(v->engine, v->stream, v->waiting_url))) {
      atomic_store(&v->notify->failed, true);
    }

    SysFreeString(v->waiting_url);
    v->waiting_url = nullptr;
  }

  bool failed = atomic_load(&v->notify->failed);

  if (failed && !v->logged) {
    v->logged = true;
    LOG("video: media foundation cannot play it, error %u, 0x%08x",
        atomic_load(&v->notify->error), atomic_load(&v->notify->status));
  }

  if (failed) {
    return (civue_video_info){.state = CIVUE_VIDEO_FAILED,
                              .texture = v->texture,
                              .width = v->width,
                              .height = v->height};
  }

  u16 ready = IMFMediaEngine_GetReadyState(v->engine);

  if (v->gfx && ready >= MF_MEDIA_ENGINE_READY_HAVE_METADATA) {
    take_picture(v);
  }

  // it stopped at its end, unless it loops.
  if (v->wanted && !v->loop && IMFMediaEngine_IsEnded(v->engine)) {
    v->ended = true;
    v->wanted = false;
  }

  f64 buffered = 0;
  IMFMediaTimeRange *ranges = nullptr;

  if (SUCCEEDED(IMFMediaEngine_GetBuffered(v->engine, &ranges))) {
    for (DWORD i = 0, n = IMFMediaTimeRange_GetLength(ranges); i < n; i++) {
      f64 end = 0;

      IMFMediaTimeRange_GetEnd(ranges, i, &end);
      buffered = MAX(buffered, seconds(end));
    }
  }

  release(ranges);

  civue_video_state state = ready >= MF_MEDIA_ENGINE_READY_HAVE_METADATA
                              ? CIVUE_VIDEO_READY
                              : CIVUE_VIDEO_LOADING;
  bool stalled = v->wanted && (atomic_load(&v->notify->waiting) ||
                               ready < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA ||
                               IMFMediaEngine_IsSeeking(v->engine));

  if (v->wanted && !stalled) {
    civue_request_repaint_after(ui, 1.0 / frame_rate(v));
  }
  else if (state == CIVUE_VIDEO_LOADING || stalled || v->texture == 0 ||
           civue_now() < v->settle_until) {
    civue_request_repaint_after(ui, POLL_SECONDS);
  }

  f64 duration = seconds(IMFMediaEngine_GetDuration(v->engine));
  f64 time = seconds(IMFMediaEngine_GetCurrentTime(v->engine));
  Stream *s = v->stream;

  if (s && !v->waiting_url && s->source.held && s->size > 0) {
    // the app's bytes past where the engine reads, as if the video took the
    // same bytes each second.
    AcquireSRWLockShared(&s->lock);
    u64 at = s->position;
    ReleaseSRWLockShared(&s->lock);

    u64 held = s->source.held(s->source.ctx, s->file, at);
    buffered = duration * (f64)MIN(held, s->size) / (f64)s->size;
    buffered = MAX(buffered, MIN(time, duration));
  }

  return (civue_video_info){
    .state = state,
    .texture = v->texture,
    .width = v->width,
    .height = v->height,
    // at its end the engine says a little past it.
    .time = duration > 0 ? MIN(time, duration) : time,
    .duration = duration,
    .buffered = buffered,
    .playing = v->wanted,
    .stalled = stalled,
    .ended = v->ended,
    .muted = IMFMediaEngine_GetMuted(v->engine),
    .volume = (f32)IMFMediaEngine_GetVolume(v->engine),
  };
}

void civue_video_play(civue_video *v) {
  if (!v) {
    return;
  }

  if (v->ended) {
    v->ended = false;
    IMFMediaEngine_SetCurrentTime(v->engine, 0);
  }

  v->wanted = true;

  // an engine with no source yet would fail to load nothing.
  if (v->waiting_url) {
    IMFMediaEngine_SetAutoPlay(v->engine, true);
  }
  else {
    IMFMediaEngine_Play(v->engine);
  }

  settle(v);
}

void civue_video_pause(civue_video *v) {
  if (!v) {
    return;
  }

  v->wanted = false;

  if (v->waiting_url) {
    IMFMediaEngine_SetAutoPlay(v->engine, false);
  }
  else {
    IMFMediaEngine_Pause(v->engine);
  }

  settle(v);
}

void civue_video_seek(civue_video *v, double to) {
  if (!v || v->waiting_url) {
    return;
  }

  v->ended = false;
  IMFMediaEngine_SetCurrentTime(v->engine, MAX(to, 0));
  settle(v);
}

void civue_video_set_muted(civue_video *v, bool muted) {
  if (v) {
    IMFMediaEngine_SetMuted(v->engine, muted);
  }
}

void civue_video_set_volume(civue_video *v, float volume) {
  if (v) {
    IMFMediaEngine_SetVolume(v->engine, CLAMP(volume, 0.0f, 1.0f));
  }
}

void civue_video_set_loop(civue_video *v, bool loop) {
  if (v) {
    v->loop = loop;
    IMFMediaEngine_SetLoop(v->engine, loop);
  }
}
