/*
 * The host's camera, for the phone's (hw/arm/emucam.c hands its frames to
 * the guest; helpers/emucam.c is the guest side).
 *
 * The host camera runs only while the guest asks for frames: it starts on
 * the first request (asynchronously; macOS may ask the user for access
 * the first time) and stops 2 s after the last, so the camera light is on
 * only while a guest app uses the camera.
 *
 * CAMERA_DEVICE=name: that camera (a substring of its name), else the
 * built-in one, else the default. CAMERA_TEST=1: a test card instead of
 * any camera (for testing without one, or without turning it on).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "hw/arm/emucam.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#include <os/lock.h>

#define CAM_IDLE_MS 2000

@interface EmucamReceiver : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end

static AVCaptureSession *cam_session;
static dispatch_queue_t cam_queue;      /* session control and frames */
static os_unfair_lock cam_lock = OS_UNFAIR_LOCK_INIT;
static CVPixelBufferRef cam_latest;     /* under cam_lock */
static int64_t cam_last_request;        /* realtime ms, under cam_lock */
static bool cam_starting, cam_running;  /* on cam_queue */
static EmucamReceiver *cam_receiver;

@implementation EmucamReceiver
- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sb
       fromConnection:(AVCaptureConnection *)connection
{
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    CVPixelBufferRef old;

    if (!pb) {
        return;
    }
    CVPixelBufferRetain(pb);
    os_unfair_lock_lock(&cam_lock);
    old = cam_latest;
    cam_latest = pb;
    os_unfair_lock_unlock(&cam_lock);
    if (old) {
        CVPixelBufferRelease(old);
    }
}
@end

static AVCaptureDevice *cam_device(void)
{
    const char *want = getenv("CAMERA_DEVICE");
    NSArray<AVCaptureDevice *> *all;
    AVCaptureDeviceDiscoverySession *ds;

    ds = [AVCaptureDeviceDiscoverySession
          discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera,
                                            AVCaptureDeviceTypeExternal]
                                mediaType:AVMediaTypeVideo
                                 position:AVCaptureDevicePositionUnspecified];
    all = ds.devices;
    for (AVCaptureDevice *d in all) {
        if (want && [d.localizedName rangeOfString:@(want)
                                           options:NSCaseInsensitiveSearch].location != NSNotFound) {
            return d;
        }
    }
    for (AVCaptureDevice *d in all) {
        if ([d.deviceType isEqualToString:AVCaptureDeviceTypeBuiltInWideAngleCamera]) {
            return d;
        }
    }
    return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
}

/* on cam_queue */
static void cam_start(void)
{
    AVCaptureDevice *dev;
    AVCaptureDeviceInput *in;
    AVCaptureVideoDataOutput *out;
    NSError *err = nil;

    if (cam_running || cam_starting) {
        return;
    }
    cam_starting = true;
    if (!cam_session) {
        dev = cam_device();
        if (!dev) {
            fprintf(stderr, "emucam: no camera on the host\n");
            cam_starting = false;
            return;
        }
        in = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
        if (!in) {
            fprintf(stderr, "emucam: %s: %s\n", dev.localizedName.UTF8String,
                    err.localizedDescription.UTF8String);
            cam_starting = false;
            return;
        }
        out = [[AVCaptureVideoDataOutput alloc] init];
        out.videoSettings = @{
            (id)kCVPixelBufferPixelFormatTypeKey:
                @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        };
        out.alwaysDiscardsLateVideoFrames = YES;
        cam_receiver = [[EmucamReceiver alloc] init];
        [out setSampleBufferDelegate:cam_receiver queue:cam_queue];
        cam_session = [[AVCaptureSession alloc] init];
        if ([cam_session canSetSessionPreset:AVCaptureSessionPreset1280x720]) {
            cam_session.sessionPreset = AVCaptureSessionPreset1280x720;
        }
        if (![cam_session canAddInput:in] || ![cam_session canAddOutput:out]) {
            fprintf(stderr, "emucam: cannot use %s\n", dev.localizedName.UTF8String);
            cam_session = nil;
            cam_starting = false;
            return;
        }
        [cam_session addInput:in];
        [cam_session addOutput:out];
        fprintf(stderr, "emucam: using %s\n", dev.localizedName.UTF8String);
    }
    [cam_session startRunning];         /* blocks until running */
    cam_running = cam_session.running;
    cam_starting = false;
}

/* on cam_queue: stop once the guest has stopped asking */
static void cam_idle(void *opaque)
{
    int64_t last;

    os_unfair_lock_lock(&cam_lock);
    last = cam_last_request;
    os_unfair_lock_unlock(&cam_lock);
    if (!cam_running) {
        return;
    }
    if (qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - last < CAM_IDLE_MS) {
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), cam_queue,
                         NULL, cam_idle);
        return;
    }
    [cam_session stopRunning];
    cam_running = false;
    os_unfair_lock_lock(&cam_lock);
    if (cam_latest) {
        CVPixelBufferRelease(cam_latest);
        cam_latest = NULL;
    }
    os_unfair_lock_unlock(&cam_lock);
}

static void cam_request_start(void *opaque)
{
    bool was = cam_running;

    if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] ==
        AVAuthorizationStatusNotDetermined) {
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                                 completionHandler:^(BOOL granted) {}];
        return;                         /* asked: try again on a later frame */
    }
    cam_start();
    if (cam_running && !was) {
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), cam_queue,
                         NULL, cam_idle);
    }
}

/* CAMERA_TEST: a test card (made once): corners and a top marked, gray steps */
static CVPixelBufferRef cam_test_card(void)
{
    static CVPixelBufferRef card;
    const int w = 1280, h = 720;

    if (card) {
        return CVPixelBufferRetain(card);
    }
    if (CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_32BGRA, NULL, &card)) {
        return NULL;
    }
    CVPixelBufferLockBaseAddress(card, 0);
    {
        uint8_t *p = CVPixelBufferGetBaseAddress(card);
        size_t bpr = CVPixelBufferGetBytesPerRow(card);

        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                uint8_t *q = p + y * bpr + x * 4;
                int g = 40 + (x * 8 / w) * 25;      /* gray steps, left to right */
                uint8_t b = g, gr = g, r = g;

                if (y < h / 8) {                    /* top band: red */
                    r = 220, gr = 40, b = 40;
                }
                if (x < w / 10 && y > h * 7 / 8) {  /* bottom left: green */
                    r = 40, gr = 200, b = 40;
                }
                if (x > w * 9 / 10 && y > h * 7 / 8) {  /* bottom right: blue */
                    r = 40, gr = 40, b = 220;
                }
                q[0] = b;
                q[1] = gr;
                q[2] = r;
                q[3] = 255;
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(card, 0);
    return CVPixelBufferRetain(card);
}

/* the newest host frame (retained), starting the camera if need be; or NULL */
static CVPixelBufferRef cam_frame(void)
{
    CVPixelBufferRef pb;

    if (getenv("CAMERA_TEST")) {
        return cam_test_card();
    }
    if (!cam_queue) {
        cam_queue = dispatch_queue_create("emucam", NULL);
    }
    os_unfair_lock_lock(&cam_lock);
    cam_last_request = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    pb = cam_latest ? CVPixelBufferRetain(cam_latest) : NULL;
    os_unfair_lock_unlock(&cam_lock);
    if (!pb) {
        dispatch_async_f(cam_queue, NULL, cam_request_start);
    }
    return pb;
}

bool emucam_host_frame(EmucamFrame *f)
{
    CVPixelBufferRef pb = cam_frame();

    if (!pb) {
        return false;
    }
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    f->token = pb;
    f->width = CVPixelBufferGetWidth(pb);
    f->height = CVPixelBufferGetHeight(pb);
    if (CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_32BGRA) {
        f->format = 0x42475241;
        f->planes[0] = CVPixelBufferGetBaseAddress(pb);
        f->bpr[0] = CVPixelBufferGetBytesPerRow(pb);
        f->planes[1] = NULL;
        f->bpr[1] = 0;
    } else {
        f->format = 0x34323066;
        for (int p = 0; p < 2; p++) {
            f->planes[p] = CVPixelBufferGetBaseAddressOfPlane(pb, p);
            f->bpr[p] = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
        }
    }
    return true;
}

void emucam_host_release(EmucamFrame *f)
{
    CVPixelBufferRef pb = f->token;

    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferRelease(pb);
}
