#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "darwin.h"

#include <civue/gfx.h>
#include <civue/video.h>
#include <civue/window.h>

// the pictures the gpu may still read from, a frame in flight or two.
constexpr u32 KEPT = 3;
// while loading or seeking, how often to look again.
constexpr f64 POLL_SECONDS = 0.05;
// a frame is asked for this long after a change while paused, for the
// picture of a seek to arrive.
constexpr f64 SETTLE_SECONDS = 0.5;

// what the system's callbacks reach the video through, emptied as it is
// freed: they may come after.
@interface CivueVideoBox : NSObject {
@public
  civue_video *video;
}
@end

@implementation CivueVideoBox
@end

// the scheme that sends an asset's loading to the app's source.
static NSString *const SOURCE_SCHEME = @"civue-video";
// how much one read of the source asks for, so a cancelled request stops soon.
constexpr usize SOURCE_CHUNK = 256 * 1024;

// answers the system's requests for bytes with the app's source. what runs on
// the file is counted in `loading`, it is closed once that is done after stop.
@interface CivueVideoLoader : NSObject <AVAssetResourceLoaderDelegate> {
@public
  // a copy, close may come after the video went.
  civue_video_source source;
  void *file;
  // where the system calls the delegate, kept free of the reads so a cancel
  // comes through while one blocks.
  dispatch_queue_t callbacks;
  dispatch_queue_t reads;
  dispatch_group_t loading;
  // the requests not cancelled nor done, and whether the video went, both
  // under @synchronized on the loader.
  NSMutableSet<AVAssetResourceLoadingRequest *> *active;
  bool stopped;
}
@end

static NSError *source_error(void) {
  return [NSError errorWithDomain:NSURLErrorDomain
                             code:NSURLErrorCannotLoadFromNetwork
                         userInfo:nil];
}

// the uti of a media type such as video/mp4, else of the url's extension. a
// vague one as application/octet-stream maps to plain data, which avfoundation
// refuses to play.
static NSString *source_uti(const char *mime, NSURL *url) {
  NSString *type = [ns_str(mime) componentsSeparatedByString:@";"].firstObject;
  UTType *uti = nil;

  type = [type
    stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];

  if (type.length > 0) {
    uti = [UTType typeWithMIMEType:type.lowercaseString];
  }

  if (![uti conformsToType:UTTypeAudiovisualContent] &&
      url.pathExtension.length > 0) {
    uti = [UTType typeWithFilenameExtension:url.pathExtension];
  }

  return [uti conformsToType:UTTypeAudiovisualContent]
           ? uti.identifier
           : UTTypeMPEG4Movie.identifier;
}

@implementation CivueVideoLoader

- (bool)isActive:(AVAssetResourceLoadingRequest *)request {
  @synchronized(self) {
    return !stopped && [active containsObject:request];
  }
}

// false when the request failed.
- (bool)describe:(AVAssetResourceLoadingRequest *)request
            info:(AVAssetResourceLoadingContentInformationRequest *)info {
  u64 size = 0;
  char type[CIVUE_VIDEO_TYPE_MAX] = {};

  if (!source.describe(source.ctx, file, &size, type)) {
    if ([self isActive:request]) {
      [request finishLoadingWithError:source_error()];
    }

    return false;
  }

  type[CIVUE_VIDEO_TYPE_MAX - 1] = 0;
  info.contentType = source_uti(type, request.request.URL);
  info.contentLength = (long long)size;
  info.byteRangeAccessSupported = YES;
  return true;
}

// runs on `reads`, true when it went well and is to be finished.
- (bool)load:(AVAssetResourceLoadingRequest *)request {
  AVAssetResourceLoadingContentInformationRequest *info =
    request.contentInformationRequest;
  AVAssetResourceLoadingDataRequest *data = request.dataRequest;

  if (![self isActive:request]) {
    return false;
  }

  if (info && ![self describe:request info:info]) {
    return false;
  }

  if (!data) {
    return true;
  }

  i64 at = data.currentOffset != 0 ? data.currentOffset : data.requestedOffset;
  bool to_end = data.requestsAllDataToEndOfResource;
  i64 left = data.requestedLength - (at - data.requestedOffset);

  while (to_end || left > 0) @autoreleasepool {
    if (![self isActive:request]) {
      return false;
    }

    usize len = to_end ? SOURCE_CHUNK : (usize)MIN(left, (i64)SOURCE_CHUNK);
    NSMutableData *chunk = [NSMutableData dataWithLength:len];
    i64 got = source.read(source.ctx, file, (u64)at, chunk.mutableBytes, len);

    if (got < 0) {
      if ([self isActive:request]) {
        [request finishLoadingWithError:source_error()];
      }

      return false;
    }

    if (got == 0) {
      break;
    }

    chunk.length = (usize)got;

    if (![self isActive:request]) {
      return false;
    }

    [data respondWithData:chunk];
    at += got;
    left -= got;
  }

  return true;
}

- (BOOL)resourceLoader:(AVAssetResourceLoader *)loader
  shouldWaitForLoadingOfRequestedResource:
    (AVAssetResourceLoadingRequest *)request {
  if (![request.request.URL.scheme isEqualToString:SOURCE_SCHEME]) {
    return NO;
  }

  // entered under the lock so stop never closes the file under a new read.
  @synchronized(self) {
    if (stopped) {
      return NO;
    }

    [active addObject:request];
    dispatch_group_enter(loading);
  }

  dispatch_async(reads, ^{
    if ([self load:request] && [self isActive:request]) {
      [request finishLoading];
    }

    @synchronized(self) {
      [self->active removeObject:request];
    }

    dispatch_group_leave(self->loading);
  });

  return YES;
}

- (void)resourceLoader:(AVAssetResourceLoader *)loader
  didCancelLoadingRequest:(AVAssetResourceLoadingRequest *)request {
  @synchronized(self) {
    [active removeObject:request];
  }
}

// on the main thread as the video goes. the file is closed, and the loader
// let go, once the last read on it returned.
- (void)stop {
  @synchronized(self) {
    if (stopped) {
      return;
    }

    stopped = true;
  }

  source.stop(source.ctx, file);
  dispatch_group_notify(loading,
                        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                          self->source.close(self->source.ctx, self->file);
                          self->file = nullptr;
                        });
}

@end

struct civue_video {
  CivueVideoBox *box;
  // the app's source behind the item, nil when the system loads it.
  CivueVideoLoader *loader;
  AVPlayer *player;
  AVPlayerItem *item;
  AVPlayerItemVideoOutput *output;
  id ended_observer;
  bool loop, ended, wanted;

  civue_gfx *gfx;
  CVMetalTextureCacheRef cache;
  CVMetalTextureRef kept[KEPT];
  u32 next_kept;
  civue_texture texture;
  u32 width, height;
  f64 fps;
  // until when a frame is asked for though it does not play.
  f64 settle_until;
};

static void settle(civue_video *v) {
  v->settle_until = civue_now() + SETTLE_SECONDS;
  civue_window_wake();
}

// the item that plays `url` through the source, nil when it does not take it.
static AVPlayerItem *source_item(civue_video *v, NSURL *url, const char *raw,
                                 const civue_video_source *source) {
  NSURLComponents *parts = [NSURLComponents componentsWithURL:url
                                      resolvingAgainstBaseURL:NO];

  parts.scheme = SOURCE_SCHEME;

  NSURL *custom = parts.URL;
  void *file = custom ? source->open(source->ctx, raw) : nullptr;

  if (!file) {
    return nil;
  }

  CivueVideoLoader *loader = [CivueVideoLoader new];

  loader->source = *source;
  loader->file = file;
  loader->callbacks =
    dispatch_queue_create("civue.video.callbacks", DISPATCH_QUEUE_SERIAL);
  loader->reads =
    dispatch_queue_create("civue.video.reads", DISPATCH_QUEUE_CONCURRENT);
  loader->loading = dispatch_group_create();
  loader->active = [NSMutableSet set];

  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:custom options:nil];

  // the resource loader holds its delegate weakly, the video holds it.
  [asset.resourceLoader setDelegate:loader queue:loader->callbacks];
  v->loader = loader;
  return [AVPlayerItem playerItemWithAsset:asset];
}

civue_video *civue_video_new(const char *url, const civue_video_options *o) {
  NSURL *at = url ? [NSURL URLWithString:ns_str(url)] : nil;

  if (!at) {
    return nullptr;
  }

  civue_video *v = own_new(sizeof(civue_video));
  NSDictionary *pixels = @{
    (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
    (id)kCVPixelBufferMetalCompatibilityKey : @YES,
  };

  if (o && o->source) {
    v->item = source_item(v, at, url, o->source);
  }

  if (!v->item) {
    v->item = [AVPlayerItem playerItemWithURL:at];
  }

  v->output =
    [[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:pixels];
  [v->item addOutput:v->output];
  v->player = [AVPlayer playerWithPlayerItem:v->item];
  v->player.actionAtItemEnd = AVPlayerActionAtItemEndPause;
  v->loop = o && o->loop;
  v->player.muted = o && o->muted;
  // a gif looping in a corner keeps no screen awake.
  v->player.preventsDisplaySleepDuringVideoPlayback = !(o && o->muted);

  v->box = [CivueVideoBox new];
  v->box->video = v;

  __weak CivueVideoBox *box = v->box;

  v->ended_observer = [NSNotificationCenter.defaultCenter
    addObserverForName:AVPlayerItemDidPlayToEndTimeNotification
                object:v->item
                 queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *) {
              CivueVideoBox *held = box;
              civue_video *self = held ? held->video : nullptr;

              if (!self) {
                return;
              }

              if (self->loop) {
                [self->player seekToTime:kCMTimeZero];
                [self->player play];
              }
              else {
                self->ended = true;
                self->wanted = false;
              }

              settle(self);
            }];

  if (o && o->autoplay) {
    v->wanted = true;
    [v->player play];
  }

  return v;
}

void civue_video_free(civue_video *v) {
  if (!v) {
    return;
  }

  // the reads fail first, then the player lets go of the requests.
  [v->loader stop];
  v->box->video = nullptr;
  v->box = nil;
  [NSNotificationCenter.defaultCenter removeObserver:v->ended_observer];
  [v->player pause];
  [v->player replaceCurrentItemWithPlayerItem:nil];
  v->ended_observer = nil;
  v->player = nil;
  v->output = nil;
  v->item = nil;
  v->loader = nil;

  for (u32 i = 0; i < KEPT; i++) {
    if (v->kept[i]) {
      CFRelease(v->kept[i]);
    }
  }

  if (v->cache) {
    CFRelease(v->cache);
  }

  if (v->texture != 0 && v->gfx) {
    civue_gfx_free_texture(v->gfx, v->texture);
  }

  own_free(v);
}

// the newest picture as the texture, kept until the gpu is surely done with
// the one it replaces.
static void take_picture(civue_video *v, CVPixelBufferRef pixels) {
  if (!v->cache) {
    id<MTLDevice> device = (__bridge id<MTLDevice>)civue_gfx_device(v->gfx);

    if (CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr,
                                  &v->cache) != kCVReturnSuccess) {
      return;
    }
  }

  usize w = CVPixelBufferGetWidth(pixels), h = CVPixelBufferGetHeight(pixels);
  CVMetalTextureRef made = nullptr;

  if (CVMetalTextureCacheCreateTextureFromImage(
        nullptr, v->cache, pixels, nullptr, MTLPixelFormatBGRA8Unorm, w, h, 0,
        &made) != kCVReturnSuccess) {
    return;
  }

  id<MTLTexture> texture = CVMetalTextureGetTexture(made);

  if (!texture) {
    CFRelease(made);
    return;
  }

  if (v->texture == 0) {
    v->texture = civue_gfx_register_texture(v->gfx, (__bridge void *)texture);
  }
  else {
    civue_gfx_update_texture(v->gfx, v->texture, (__bridge void *)texture);
  }

  if (v->kept[v->next_kept]) {
    CFRelease(v->kept[v->next_kept]);
  }

  v->kept[v->next_kept] = made;
  v->next_kept = (v->next_kept + 1) % KEPT;
  v->width = (u32)w;
  v->height = (u32)h;
  CVMetalTextureCacheFlush(v->cache, 0);
}

static f64 frame_rate(civue_video *v) {
  if (v->fps > 0) {
    return v->fps;
  }

  for (AVPlayerItemTrack *track in v->item.tracks) {
    if ([track.assetTrack.mediaType isEqualToString:AVMediaTypeVideo]) {
      f64 fps = track.currentVideoFrameRate;

      fps = fps > 0 ? fps : track.assetTrack.nominalFrameRate;
      v->fps = fps > 0 ? MIN(fps, 120.0) : 0;
    }
  }

  return v->fps > 0 ? v->fps : 30;
}

static f64 seconds(CMTime t) {
  f64 s = CMTIME_IS_NUMERIC(t) ? CMTimeGetSeconds(t) : 0;

  return isfinite(s) && s > 0 ? s : 0;
}

civue_video_info civue_video_frame(civue_ui *ui, civue_video *v) {
  if (!v) {
    return (civue_video_info){.state = CIVUE_VIDEO_FAILED};
  }

  if (ui->gfx && v->gfx != ui->gfx) {
    v->gfx = ui->gfx;
  }

  AVPlayerItemStatus status = v->item.status;
  CMTime now = [v->output itemTimeForHostTime:CACurrentMediaTime()];

  if (v->gfx && [v->output hasNewPixelBufferForItemTime:now]) {
    CVPixelBufferRef pixels = [v->output copyPixelBufferForItemTime:now
                                                 itemTimeForDisplay:nullptr];

    if (pixels) {
      take_picture(v, pixels);
      CVPixelBufferRelease(pixels);
    }
  }

  f64 buffered = 0;

  for (NSValue *range in v->item.loadedTimeRanges) {
    CMTimeRange r = range.CMTimeRangeValue;

    buffered = MAX(buffered, seconds(CMTimeRangeGetEnd(r)));
  }

  bool stalled = v->player.timeControlStatus ==
                 AVPlayerTimeControlStatusWaitingToPlayAtSpecifiedRate;
  bool failed = status == AVPlayerItemStatusFailed;
  civue_video_state state = failed ? CIVUE_VIDEO_FAILED
                            : status == AVPlayerItemStatusReadyToPlay
                              ? CIVUE_VIDEO_READY
                              : CIVUE_VIDEO_LOADING;

  if (!failed) {
    bool moving = v->wanted && !stalled && state == CIVUE_VIDEO_READY;

    if (moving) {
      civue_request_repaint_after(ui, 1.0 / frame_rate(v));
    }
    else if (state == CIVUE_VIDEO_LOADING || stalled || v->texture == 0 ||
             civue_now() < v->settle_until) {
      civue_request_repaint_after(ui, POLL_SECONDS);
    }
  }

  return (civue_video_info){
    .state = state,
    .texture = v->texture,
    .width = v->width,
    .height = v->height,
    .time = seconds(v->player.currentTime),
    .duration = seconds(v->item.duration),
    .buffered = buffered,
    .playing = v->wanted,
    .stalled = stalled,
    .ended = v->ended,
    .muted = v->player.muted,
    .volume = v->player.volume,
  };
}

void civue_video_play(civue_video *v) {
  if (!v) {
    return;
  }

  if (v->ended) {
    v->ended = false;
    [v->player seekToTime:kCMTimeZero];
  }

  v->wanted = true;
  [v->player play];
  settle(v);
}

void civue_video_pause(civue_video *v) {
  if (!v) {
    return;
  }

  v->wanted = false;
  [v->player pause];
  settle(v);
}

void civue_video_seek(civue_video *v, double to) {
  if (!v) {
    return;
  }

  __weak CivueVideoBox *box = v->box;

  v->ended = false;
  [v->player seekToTime:CMTimeMakeWithSeconds(MAX(to, 0), 600)
        toleranceBefore:kCMTimeZero
         toleranceAfter:kCMTimeZero
      completionHandler:^(BOOL) {
        dispatch_async(dispatch_get_main_queue(), ^{
          CivueVideoBox *held = box;

          if (held && held->video) {
            settle(held->video);
          }
        });
      }];
  settle(v);
}

void civue_video_set_muted(civue_video *v, bool muted) {
  if (v) {
    v->player.muted = muted;
    v->player.preventsDisplaySleepDuringVideoPlayback = !muted;
  }
}

void civue_video_set_volume(civue_video *v, float volume) {
  if (v) {
    v->player.volume = CLAMP(volume, 0.0f, 1.0f);
  }
}

void civue_video_set_loop(civue_video *v, bool loop) {
  if (v) {
    v->loop = loop;
  }
}
