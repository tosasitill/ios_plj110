/* SPDX-License-Identifier: MIT
 * HakiOS 63fc2b4 userland import, PLJ110 adaptation 2026. See LICENSE.hakios.
 */
/* PLJ110_ENTRY27 selects the isolated, explicitly called D93 factory/layout
 * from the r94 capture experiment. It does not build the 16.x installer.
 * The D22 notes below describe the legacy default only. */
/*
 * The phone's cameras as Darwin's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libhakios.media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in Darwin userland 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/hakios-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: only an ordinary single-frame StillImageCaptureNow request is admitted on the
 * StillImage output; bracket/ZSL/flash-on/unknown options are rejected, not silently downgraded.
 * (There is no time-machine buffer.) Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("PLJ110 CAMERA MEDIA: ..."), once per property.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Block.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <limits.h>
#include <pthread.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "camera_isp.h"
#include <stdatomic.h>
#include <sys/ioctl.h>
#ifdef PLJ110_ENTRY27
#include <ptrauth.h>
#define PLJ110_D93_GRAPH 1
#if !__has_feature(ptrauth_calls)
#error 24A446 MediaCapture requires an arm64e build
#endif
#endif
#include "../kernel/src/bsd/dev/plj110_camera.h"
#include "camera_stop.h"
#include "camera_status.h"
#include "camera_first.h"
#include "camera_profile.h"
#include "switch27.h"
#ifdef PLJ110_D93_GRAPH
#include "../torch/driver_io.h"
#endif
_Static_assert(sizeof(struct hakios_camera_frame)==120,"RAW10 v2 wire layout");
_Static_assert(__builtin_offsetof(struct hakios_camera_frame,sof_time_lo)==100,"RAW10 timing offset");
_Static_assert(sizeof(struct plj110_camera_switch_capacity)==32,"read-only switch capacity ABI");

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

void
hakios_camera_say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "PLJ110 CAMERA MEDIA: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
	line[n - 1] = 0;
	plj110_camera_kernel_say(line);
}
#define say hakios_camera_say

/* diag29: worker stage watchdog. Globals only (never the stream, which may be
 * gone); a generation ends the watchdog when its worker exits. */
static _Atomic(const char *) wd_stage = "start";
static _Atomic uint64_t wd_since, wd_frames, wd_gen;
static inline void
wd_mark(const char *stage)
{
	atomic_store(&wd_since, mach_absolute_time());
	atomic_store(&wd_stage, stage);
}
static void *
wd_thread(void *context)
{
	uint64_t gen = (uint64_t)(uintptr_t)context, seen_since = 0;
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	pthread_setname_np("hakios-camera-wd");
	while (atomic_load(&wd_gen) == gen) {
		usleep(500000);
		uint64_t since = atomic_load(&wd_since);
		uint64_t ms = (mach_absolute_time() - since) * tb.numer / tb.denom / 1000000;
		if (atomic_load(&wd_gen) == gen && ms >= 1500 && since != seen_since) {
			seen_since = since;
			say("worker stuck: stage=%s for %llu ms (frames delivered %llu)", atomic_load(&wd_stage),
			    (unsigned long long)ms, (unsigned long long)atomic_load(&wd_frames));
		} else if (since == seen_since && ms >= 5000 && ms % 5000 < 500) {
			say("worker still stuck: stage=%s for %llu ms", atomic_load(&wd_stage), (unsigned long long)ms);
		}
	}
	return NULL;
}

/* ---- CoreMedia's derived objects, as Darwin userland 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;

#ifdef PLJ110_ENTRY27
struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x3af8) invalidate)(CMBaseObjectRef);
	void            (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x5680) finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x9725) copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x2724) set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	const void *    notification_barrier;
	const void *    protocols;
	const void *    reserved0;
	const void *    reserved1;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void * __ptrauth(ptrauth_key_process_independent_code, 1, 0x14b9) processing_session_create;
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x0d64) request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x8abf) relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void * __ptrauth(ptrauth_key_process_independent_code, 1, 0x7227) pearl_calibration;
	void *          reserved0;
	void *          reserved1;
	void *          reserved2;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x0d9f) start)(CMBaseObjectRef);
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0x82f5) stop)(CMBaseObjectRef);
	OSStatus        (* __ptrauth(ptrauth_key_process_independent_code, 1, 0xd980) add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
	void *          reserved0;
	void *          reserved1;
};
struct device_vtable {
	const void *    reserved;
	const struct base_class * __ptrauth(ptrauth_key_process_independent_data, 1, 0xb911) base;
	const struct device_class * __ptrauth(ptrauth_key_process_independent_data, 1, 0xe0cc) derived;
};
struct stream_vtable {
	const void *    reserved;
	const struct base_class * __ptrauth(ptrauth_key_process_independent_data, 1, 0xb911) base;
	const struct stream_class * __ptrauth(ptrauth_key_process_independent_data, 1, 0x49c6) derived;
};
struct sync_group_class {
	uint64_t version; /* v1: stream-owned lifecycle, no group Stop */
};
struct sync_group_vtable {
	const void *reserved;
	const struct base_class * __ptrauth(ptrauth_key_process_independent_data, 1, 0xb911) base;
	const struct sync_group_class * __ptrauth(ptrauth_key_process_independent_data, 1, 0x06b0) derived;
};
#else
struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};
#endif

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const void *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
#ifdef PLJ110_ENTRY27
static CMBaseClassID (*sync_group_class_id)(void);
#endif
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_telephoto;
static CFStringRef port_ultrawide;
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */
static CFStringRef flash_off;           /* real 20H392 String enum, not a numeric mode */
static Class block_class[3];            /* real libclosure concrete block classes, not arbitrary CF values */

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor",
};
static CFStringRef md_key[MD_KEYS];
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
#ifdef PLJ110_ENTRY27
	sync_group_class_id = dlsym(RTLD_DEFAULT, "FigCaptureSynchronizedStreamsGroupGetClassID");
#endif
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
    port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingTelephotoCamera");
    port_telephoto = port != NULL ? *port : NULL;
    port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingSuperWideCamera");
    port_ultrawide = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCaptureFlashMode_ForceFlashOff");
	flash_off = port != NULL ? *port : NULL;
	if (flash_off == NULL || CFGetTypeID(flash_off) != CFStringGetTypeID()) {
		say("capture flash-off enum unavailable: no capture device");
		return false;
	}
	block_class[0] = dlsym(RTLD_DEFAULT, "_NSConcreteStackBlock");
	block_class[1] = dlsym(RTLD_DEFAULT, "_NSConcreteMallocBlock");
	block_class[2] = dlsym(RTLD_DEFAULT, "_NSConcreteGlobalBlock");
	if (block_class[0] == Nil || block_class[1] == Nil || block_class[2] == Nil) {
		say("libclosure concrete block classes unavailable: no capture device");
		return false;
	}
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL || md_key[MD_PTS] == NULL) {
		say("frame-bound metadata/port/PTS keys unavailable (md=%d port=%d pts=%d): no capture device",
		    md_attachment != NULL, md_key[MD_PORT] != NULL, md_key[MD_PTS] != NULL);
		return false;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia/CMCapture symbols missing (dc=%d ds=%d devid=%d stid=%d back=%d front=%d): no camera",
		    derived_create != NULL, derived_storage != NULL, device_class_id != NULL,
		    stream_class_id != NULL, port_back != NULL, port_front != NULL);
		return false;
	}
	return true;
}

static pthread_once_t media_functions_once = PTHREAD_ONCE_INIT;
static bool media_functions_usable;

static void
media_functions_init(void)
{
	media_functions_usable = find_functions();
}

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[300] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
		CFRelease(d);
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
	{ "ModuleInfo", "Collection", "ReadOnly" }, { "OpticalCenter", "Collection", "ReadOnly" },
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	/* r2201: BWFigVideoCaptureDevice init compares the stream's APS mode with
	 * D421 AVCaptureSession.plist autoFocusPositionSensorMode (BackWide 8) and
	 * fails the whole video configuration on mismatch (r2200 unified log
	 * 07:42:24.698 "apsMode does not match between HW/FW = 0 & plist value = 8").
	 * TimeMachinePTSRange is read on the photo path (07:42:19.99, -12787). */
	{ "AutoFocusPositionSensorMode", "Number", "ReadOnly" },
	{ "TimeMachinePTSRange", "Collection", "ReadOnly" },
	/* 24A446 BWFigVideoCaptureSynchronizedStreamsGroup init: when every stream
	 * declares CameraViewMatrix it skips the group Extrinsics read (which
	 * otherwise fails -12787 on our singleton groups). 48-byte row-major 3x4. */
	{ "CameraViewMatrix", "Data", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" },
	 { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "String", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" }, { "FaceDetectionConfiguration", "Dictionary", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
};
#ifdef PLJ110_D93_GRAPH
static const struct prop back_torch_props[] = {
	{ "TorchLevel", "Number", "ReadWrite" },
	{ "TorchActive", "Boolean", "ReadOnly" },
	{ "TorchOverheated", "Boolean", "ReadOnly" },
	{ "LowCurrentTorchEnabled", "Boolean", "ReadOnly" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadOnly" },
};
#endif

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

#ifdef PLJ110_D93_GRAPH
static CFDictionaryRef
supported_stream(bool include_torch)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)supported(stream_props,
	    sizeof(stream_props) / sizeof(stream_props[0]));

	if (include_torch) {
		for (size_t idx = 0; idx < sizeof(back_torch_props) / sizeof(back_torch_props[0]); idx++) {
			CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

			put(one, "PropertyType", CFStringCreateWithCString(NULL, back_torch_props[idx].type, kCFStringEncodingUTF8));
			put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, back_torch_props[idx].access, kCFStringEncodingUTF8));
			put(all, back_torch_props[idx].name, one);
		}
	}
	return all;
}

static pthread_once_t cmcapture_profile_once = PTHREAD_ONCE_INIT;
static bool cmcapture_profile_d421;

static void
cmcapture_profile_init(void)
{
	char target[PATH_MAX];
	ssize_t length = readlink("/System/Library/PrivateFrameworks/CMCapture.framework/D93",
	    target, sizeof(target) - 1);

	if (length > 0) {
		target[length] = '\0';
		if ((size_t)length >= 4 && strcmp(target + length - 4, "D421") == 0 &&
		    ((size_t)length == 4 || target[length - 5] == '/')) {
			cmcapture_profile_d421 = true;
		}
	}
}

static bool
cmcapture_uses_d421(void)
{
	pthread_once(&cmcapture_profile_once, cmcapture_profile_init);
	return cmcapture_profile_d421;
}
#endif

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[3] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 3, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 3; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

#ifdef PLJ110_D93_GRAPH
struct format27_spec {
	int sensor_w, sensor_h;
	int hq_w, hq_h;
	int fes_w, fes_h;
	int sensor_crop_w, sensor_crop_h;
	int fes_crop_w, fes_crop_h;
	int out_w, out_h;
	int max_fps;
	bool binned;
	bool sifr_enabled;
	int sifr_binning;
};

static CFDictionaryRef
format27(const struct format27_spec *spec, double fov, int raw_width, int raw_height)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;
	int crop_w = spec->sensor_crop_w > 0 ? spec->sensor_crop_w : spec->sensor_w;
	int crop_h = spec->sensor_crop_h > 0 ? spec->sensor_crop_h : spec->sensor_h;
	/* D93 crop descriptors are preset lookup keys, not a license to
	 * report more physical detail than the current sensor supplies. */
	int width = spec->out_w, height = spec->out_h;
	if (width > raw_width) {
		width = raw_width;
		height = (width * spec->out_h / spec->out_w) & ~1;
	}
	if (height > raw_height) {
		height = raw_height;
		width = (height * spec->out_w / spec->out_h) & ~15;
	}

	if (!f || !outputs || CMVideoFormatDescriptionCreate(NULL, PF_420F,
	    spec->sensor_w, spec->sensor_h, NULL, &fd) || !fd) {
		if (f) CFRelease(f);
		if (outputs) CFRelease(outputs);
		return NULL;
	}
	put(f, "FormatDescription", fd);
	put(f, "VideoMinFrameRate", number_f(PLJ110_CAMERA_MIN_FRAME_RATE));
	put(f, "VideoMaxFrameRate", number_f(spec->max_fps));
	put(f, "VideoIsBinned", CFRetain(spec->binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(spec->binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(spec->binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(width));
	put(f, "VideoMaxHeight", number_i(height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(spec->sensor_w));
	put(f, "SensorHeight", number_i(spec->sensor_h));
	if (spec->hq_w > 0 && spec->hq_h > 0) {
		put(f, "HighQualitySensorWidth", number_i(spec->hq_w));
		put(f, "HighQualitySensorHeight", number_i(spec->hq_h));
	}
	if (spec->fes_w > 0 && spec->fes_h > 0) {
		put(f, "FrontEndScalerOutputWidth", number_i(spec->fes_w));
		put(f, "FrontEndScalerOutputHeight", number_i(spec->fes_h));
	}
	if (spec->fes_crop_w > 0 && spec->fes_crop_h > 0) {
		put(f, "CropWidthForFES", number_i(spec->fes_crop_w));
		put(f, "CropHeightForFES", number_i(spec->fes_crop_h));
	}
	put(f, "SIFREnabled", CFRetain(spec->sifr_enabled ? kCFBooleanTrue : kCFBooleanFalse));
	if (spec->sifr_binning > 0) {
		put(f, "SIFRBinningFactor", number_i(spec->sifr_binning));
	}
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));
	put(f, "SensorCropWidth", number_i(crop_w));
	put(f, "SensorCropHeight", number_i(crop_h));
	put(f, "PreGDCSensorCropWidth", number_i(spec->out_w));
	put(f, "PreGDCSensorCropHeight", number_i(spec->out_h));
	put(f, "PostGDCCropWidth", number_i(spec->out_w));
	put(f, "PostGDCCropHeight", number_i(spec->out_h));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(spec->out_w));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(spec->out_h));

	put(outputs, "PrimaryScaler", output_info(width, height));
	put(outputs, "SecondaryScaler", output_info(width, height));
	put(outputs, "StillImage", output_info(width, height));
	put(f, "SupportedOutputs", outputs);
	return f;
}
#else
static CFDictionaryRef
format(int sensor_width, int sensor_height, int max_fps, bool binned, double fov)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;

	CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, NULL, &fd);
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(PLJ110_CAMERA_MIN_FRAME_RATE));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(sensor_width));
	put(f, "SensorCropHeight", number_i(sensor_height));
	put(f, "PreGDCSensorCropWidth", number_i(sensor_width));
	put(f, "PreGDCSensorCropHeight", number_i(sensor_height));
	put(f, "PostGDCCropWidth", number_i(sensor_width));
	put(f, "PostGDCCropHeight", number_i(sensor_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(sensor_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(sensor_height));

	put(outputs, "PrimaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "SecondaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "StillImage", output_info(sensor_width, sensor_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}
#endif

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	bool            enabled_known;          /* an explicit false must not be overridden by the preview default */
#ifdef PLJ110_D93_GRAPH
	bool            bt709;                  /* real transfer function, covered by revision */
#endif
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	uint64_t        revision;               /* config/handler/enable admission, monotonic within this object */
	bool            said_shape;
	uint64_t        delivered, refused;
	uint64_t        last_pts_units;         /* real SOF host timestamp per output, across rear switches */
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	bool            said_pool;
};

static void let_go(struct output *out);
static void detach_held(struct output *out, CVPixelBufferRef release[HELD]);

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        16              /* (the most the iPhone X's wide camera zooms digitally) */

/*
 * The device's cameras, a stream each, as the iPhone X's are in CMCapture's D22/AVCaptureSession.plist
 * (its devices' uniqueIDs, and the stream formats its formats and presets are matched to by sensor size
 * and frame rate): the wide camera as the back camera, the front one as the front camera. The kernel
 * gives one sensor's frames at a time; a stream's frames start with its own sensor's (see worker()).
 */
static const struct camera {
	uint32_t        sensor;         /* the kernel's (the frames' sensor, HAKIOS_CAMERA_SENSOR) */
	const char      *name, *unique_id;
	bool            turned;         /* its sensor the other way up from the iPhone's: the pictures turned half round */
	double          focal_length, f_number, pixel_size, fov;
	int             formats[2][3];  /* sensor width, height, frames a second of "Photo" and of a video format */
} cameras[4] = {
	{ 1, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 4.0, 1.8, 1.22, 65.0,
	  { { 4032, 3024, 30 }, { 4096, 3072, 30 } } },        /* "Photo", "PLJ110-Video-30" */
	{ 2, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", true, 2.87, 2.2, 1.0, 70.0,
	  { { 3088, 2320, 30 }, { 3264, 2448, 30 } } },        /* same real preview mode, cropped output */
    /* Exact D22 standalone telephoto ID:2/port, not virtual dual ID:3.
     * Optical fields remain a D22-compatible descriptor, not PLJ110 calibration. */
    { PLJ110_CAMERA_TELEPHOTO, "Back Telephoto Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:2",
      false, 6.0, 2.6, 1.0, 28.0, { {4032,3024,30}, {4096,3072,30} } },
    { PLJ110_CAMERA_ULTRAWIDE, "Back Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:5",
      false, 1.54, 2.0, 1.0, 115.0, { {4032,3024,30}, {4096,3072,30} } },
};

/* PLJ110 rear zoom policy, relative to the wide camera: 0.6 / 1 / 3 anchors.
 * These are UI routing anchors, NOT measured focal/FOV calibration or an
 * Apple synchronized/fusion device. Only positively ready physical lenses
 * are eligible; a missing tele keeps wide digital zoom, never a fake tele. */
struct lens_choice { uint32_t sensor; float base_zoom, requested_zoom; };
struct stream;
static double stream_format_max_fps(struct stream *s);
static struct lens_choice rear_lens(uint32_t sensor,uint32_t mask,float zoom)
{
    struct lens_choice c={sensor,1,zoom};
    if(sensor!=PLJ110_CAMERA_BACK)return c;
    if(zoom<1 && (mask&(1u<<PLJ110_CAMERA_ULTRAWIDE))) {
        c.sensor=PLJ110_CAMERA_ULTRAWIDE;c.base_zoom=0.6f;
    } else if(zoom>=3 && (mask&(1u<<PLJ110_CAMERA_TELEPHOTO))) {
        c.sensor=PLJ110_CAMERA_TELEPHOTO;c.base_zoom=3;
    }
    return c;
}

static mach_timebase_info_data_t camera_timebase;
static pthread_once_t camera_timebase_once = PTHREAD_ONCE_INIT;
static void camera_timebase_init(void) { mach_timebase_info(&camera_timebase); }
static double elapsed_ms(uint64_t now, uint64_t then)
{
    pthread_once(&camera_timebase_once, camera_timebase_init);
    return now >= then && camera_timebase.denom ?
        (double)(now - then) * camera_timebase.numer / camera_timebase.denom / 1e6 : 0;
}

struct still_request {
	struct still_request *next;
	uint64_t ticket, not_before, run_epoch;
	CFDictionaryRef options; /* immutable, validated single-frame options; no caller-owned mutable leaves */
};

/* One RAW completion per request. Do not let an absent consumer build an unbounded shutter FIFO. */
#define STILL_REQUEST_LIMIT 32u
#define STILL_OPTION_LIMIT 32

/* These are actual 20H392 CFString values. Only explicit OFF is supported for these features.
 * All other keys (including empty bracket arrays, tone/NR configuration and unknown IDs) fail
 * closed until their own input -> physical capture -> output contract has an implementation. */
static const char *const still_disabled_options[] = {
	"AttachFocusPixelData", "AttachSushiRaw", "AttachSashimiRaw",
	"GenerateRedEyeAuxiliaryImage", "GenerateRedEyeAuxiliaryImageForSlave",
	"SynchronizedStreamsDeliverFromMasterStreamOnly", "ChromaNoiseReductionEnabled",
	"KeypointDetectionEnabledOverride", "HighlightRecoveryEnabledOverride",
	"DeliverLocalHistogramsMetadata", "DeliverLocalHistogramClippingData",
	"DeliverLTMLookUpTableMetadata", "DeliverLumaHistogram",
};

/* CMCapture uses both CFBoolean and NSNumber(numberWithBool:). Reject lossy truthiness. */
static bool
still_boolean(CFTypeRef value, bool *enabled)
{
	if (value == NULL) return false;
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		*enabled = CFBooleanGetValue(value);
		return true;
	}
	if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		double number;

		if (!CFNumberGetValue(value, kCFNumberDoubleType, &number) || !isfinite(number) ||
		    (number != 0 && number != 1)) return false;
		*enabled = number == 1;
		return true;
	}
	return false;
}

static OSStatus
still_options_copy(CFTypeRef value, CFDictionaryRef *result)
{
	const void *keys[STILL_OPTION_LIMIT], *values[STILL_OPTION_LIMIT];
	CFIndex count = 0;
	OSStatus status = 0;

	*result = NULL;
	/* H10ISP accepts NULL as the ordinary default request; non-NULL must be a dictionary. */
	if (value != NULL) {
		if (CFGetTypeID(value) != CFDictionaryGetTypeID()) return ERR_PARAM;
		count = CFDictionaryGetCount(value);
		if (count < 0 || count > STILL_OPTION_LIMIT) return ERR_PARAM;
		CFDictionaryGetKeysAndValues(value, keys, values);
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutable(NULL, count, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	if (copy == NULL) return ERR_NOT_AVAILABLE;
	for (CFIndex i = 0; i < count; i++) {
		if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID() || CFStringGetLength(keys[i]) > 127) {
			status = ERR_PARAM;
			break;
		}
		CFStringRef canonical = NULL;
		CFTypeRef leaf = values[i];

		if (key_is(keys[i], "FlashMode")) {
			if (leaf == NULL || CFGetTypeID(leaf) != CFStringGetTypeID()) status = ERR_PARAM;
			else if (!CFEqual(leaf, flash_off)) status = ERR_UNSUPPORTED;
			else {
				canonical = CFRetain(CFSTR("FlashMode"));
				leaf = flash_off;
			}
		} else if (key_is(keys[i], "UnifiedBracketedCaptureParams")) {
			/* 24A446 attaches this to every shutter press (r2200 101.325 s: rejecting it
			 * left photographs=0). The bridge delivers one ordinary still for the ticket;
			 * keep the caller's value for downstream and log it once to check the count. */
			if (leaf == NULL) status = ERR_PARAM;
			else {
				canonical = CFRetain(CFSTR("UnifiedBracketedCaptureParams"));
				say_once("stream: still option kept, single frame delivered", keys[i], leaf);
			}
		} else {
			for (size_t j = 0; j < sizeof(still_disabled_options) / sizeof(still_disabled_options[0]); j++) {
				if (!key_is(keys[i], still_disabled_options[j])) continue;
				bool enabled;

				if (!still_boolean(leaf, &enabled)) status = ERR_PARAM;
				else if (enabled) status = ERR_UNSUPPORTED;
				else canonical = CFStringCreateWithCString(NULL, still_disabled_options[j], kCFStringEncodingUTF8);
				/* CFBoolean/CFNumber are immutable; never retain the caller's mutable string key. */
				if (!status && canonical == NULL) status = ERR_NOT_AVAILABLE;
				break;
			}
			if (!status && canonical == NULL) status = ERR_UNSUPPORTED;
		}
		if (status) {
			/* Do not expand an unsupported nested array/dictionary or arbitrary CF object's description. */
			say_once("stream: rejected still option", keys[i], NULL);
			if (canonical != NULL) CFRelease(canonical);
			break;
		}
		CFDictionarySetValue(copy, canonical, leaf);
		CFRelease(canonical);
	}
	if (!status) {
		*result = CFDictionaryCreateCopy(NULL, copy);
		if (*result == NULL) status = ERR_NOT_AVAILABLE;
	}
	CFRelease(copy);
	return status;
}

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
#ifndef PLJ110_D93_GRAPH
	CFDictionaryRef colour_info;    /* legacy VideoOutputsColorInfo round-trip */
#endif
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	uint64_t        stills_issued, stills_consumed, run_epoch;
	struct still_request *stills_head, *stills_tail;
	bool            callback_active; /* graph output mutations cannot retire an admitted handler */
	bool            stopping;        /* no new shutter tickets may race the old run's cancellation */
	_Atomic int     format_index;
	_Atomic double  min_fps, max_fps;
	_Atomic double  allowed_fps;
	_Atomic bool    recording;      /* recording state, not an encoded/file-completion receipt */
	_Atomic float   zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */

    uint32_t ready_mask; /* constructor's qualified physical backend mask */
    uint32_t physical_sensor; /* worker-owned, selected before first RAW read */
    float applied_zoom, base_zoom;
    bool lens_switching; /* protected by lock; blocks new shutter tickets */
	const struct camera *camera;
	CFStringRef     port;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t       worker;
	_Atomic bool    running;
	_Atomic bool    graph_running;  /* the capture graph has started this stream: frames may be given out */
	bool            worker_started;
	bool            shadow;  /* begun while another stream streams: no hardware, no frames (protected by capture_control) */
	bool            prewarm_only; /* sensor started at device create, graph not started yet (protected by capture_control) */
#ifdef PLJ110_D93_GRAPH
	struct PLJ110Torch27 torch_writer;
#else
	int             torch;
#endif
	_Atomic uint64_t frames, stills_given;
	_Atomic int     first_errno, stop_errno, close_errno;
	int             camera_fd; /* owned by this worker; selected synchronously */
};

/* Global native-device transitions are serialized across every Fig device, not a weak two-stream array.
 * Workers never take this mutex; callback reentry fails rather than deadlocking a transition's join. */
static pthread_mutex_t capture_control = PTHREAD_MUTEX_INITIALIZER;
static CMBaseObjectRef active_stream;   /* strong reference, released only after successful worker join */
static _Atomic int capture_retire_errno;
static __thread bool camera_worker_thread;
static __thread struct stream *camera_worker_stream;

static void
stream_fault(struct stream *s, int error)
{
	int zero = 0;

	if (error) atomic_compare_exchange_strong(&s->first_errno, &zero, error);
}

static void
still_release(struct still_request *request)
{
	if (request == NULL) return;
	if (request->options != NULL) CFRelease(request->options);
	free(request);
}

static void
stills_release(struct still_request *request)
{
	while (request != NULL) {
		struct still_request *next = request->next;

		still_release(request);
		request = next;
	}
}

static int
close_camera_once(struct stream *s, int fd)
{
	struct plj110_camera_stop receipt;
	int stop_error = plj110_camera_stop_once(fd, &receipt);

	/* A failed close may already have consumed the descriptor. Never retry it or touch that fd again. */
	int error = close(fd) == 0 ? 0 : errno;

	s->camera_fd = -1;
	if (stop_error) atomic_store(&s->stop_errno, stop_error);
	if (error) atomic_store(&s->close_errno, error);
	if (stop_error || error) {
		int zero = 0;
		int retire_error = stop_error ? stop_error : error;

		atomic_compare_exchange_strong(&capture_retire_errno, &zero, retire_error);
		stream_fault(s, retire_error);
	}
	say("capture retirement: sensor=%u flags=%x generation=%llu/%llu attempted=%x/%x readers=%u/%u "
	    "state=%x/%x receipt_errno=%u stop_errno=%d close_errno=%d", receipt.sensor, receipt.flags,
	    (unsigned long long)receipt.generation_before, (unsigned long long)receipt.generation_after,
	    receipt.owned_before, receipt.owned_after, receipt.readers_before, receipt.readers_after,
	    receipt.state_before, receipt.state_after, receipt.last_errno, stop_error, error);
	return stop_error ? stop_error : error;
}


/* The selected format's VideoMaxFrameRate (30 unless a VIDEO60-backed row). */
static double stream_format_max_fps(struct stream *s)
{
	double fps = PLJ110_CAMERA_MAX_FRAME_RATE;
	int i = atomic_load(&s->format_index);
	if (s->formats && i >= 0 && i < CFArrayGetCount(s->formats)) {
		CFDictionaryRef f = CFArrayGetValueAtIndex(s->formats, i);
		CFNumberRef n = f ? CFDictionaryGetValue(f, CFSTR("VideoMaxFrameRate")) : NULL;
		double v = 0;
		if (n && CFGetTypeID(n) == CFNumberGetTypeID() && CFNumberGetValue(n, kCFNumberDoubleType, &v) &&
		    isfinite(v) && v > fps) fps = v > PLJ110_CAMERA_MAX_FRAME_RATE_HS ? PLJ110_CAMERA_MAX_FRAME_RATE_HS : v;
	}
	return fps;
}
/* A VIDEO60 format stays on the main lens: the other rear sensors read out
 * at 30 only, below that format's frame contract. Zoom stays digital (>=1). */
static struct lens_choice stream_lens(struct stream *s, float zoom)
{
	bool hs = stream_format_max_fps(s) > PLJ110_CAMERA_MAX_FRAME_RATE;
	struct lens_choice c = rear_lens(s->camera->sensor,
	    hs ? (s->ready_mask & (1u << PLJ110_CAMERA_BACK)) : s->ready_mask, zoom);
	if (hs && c.requested_zoom < 1) c.requested_zoom = 1;
	return c;
}
/* Kernel HAKIOS_CAMERA_SENSOR mode for this physical sensor and format. */
static uint32_t stream_kernel_mode(struct stream *s, uint32_t sensor)
{
	return sensor == PLJ110_CAMERA_BACK && stream_format_max_fps(s) > PLJ110_CAMERA_MAX_FRAME_RATE ?
	    HAKIOS_CAMERA_MODE_VIDEO60 : ~0u;
}
/* Start the physical sensor; a kernel without VIDEO60 tables falls back to
 * the 30 fps readout (and says so) rather than failing the stream. */
static ssize_t stream_select_sensor(struct stream *s, int device, uint32_t sensor)
{
	struct hakios_camera_command select = { .command = HAKIOS_CAMERA_SENSOR, .a = sensor,
	    .b = stream_kernel_mode(s, sensor) };
	ssize_t sent = write(device, &select, sizeof(select));
	if (sent != sizeof(select) && select.b != ~0u && errno == ENOTSUP) {
		say("stream: sensor %u VIDEO60 refused (ENOTSUP); 30 fps readout", sensor);
		select.b = ~0u;
		sent = write(device, &select, sizeof(select));
	} else if (sent == sizeof(select) && select.b != ~0u) {
		say("stream: sensor %u VIDEO60 readout (4096x2304 @60)", sensor);
	}
	return sent;
}
static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

static CFStringRef
output_key(unsigned i)
{
	switch (i) {
	case 0: return CFSTR("PrimaryScaler");
	case 1: return CFSTR("SecondaryScaler");
	case 2: return CFSTR("StillImage");
	default: return NULL;
	}
}

#ifdef PLJ110_D93_GRAPH
/* 24A446's 15588 error checks the StillImage output's nested colour
 * dictionary even before the first frame. Its ordinary 601/709 still
 * format uses the BT.709 transfer, not the sRGB transfer of our preview.
 * Expose only conversions that deliver() can actually perform. */
static CFStringRef
output_transfer(bool bt709)
{
	return bt709 ? kCVImageBufferTransferFunction_ITU_R_709_2 :
	    kCVImageBufferTransferFunction_sRGB;
}

static CFDictionaryRef
output_color_info_copy(struct stream *s)
{
	bool bt709[OUTPUTS];
	pthread_mutex_lock(&s->lock);
	for (unsigned i = 0; i < OUTPUTS; ++i) bt709[i] = s->out[i].bt709;
	pthread_mutex_unlock(&s->lock);
	CFMutableDictionaryRef info = CFDictionaryCreateMutable(NULL, OUTPUTS,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (!info) return NULL;
	const void *keys[] = { kCVImageBufferColorPrimariesKey, kCVImageBufferYCbCrMatrixKey,
	    kCVImageBufferTransferFunctionKey };
	for (unsigned i = 0; i < OUTPUTS; ++i) {
		const void *values[] = { kCVImageBufferColorPrimaries_ITU_R_709_2,
		    kCVImageBufferYCbCrMatrix_ITU_R_601_4, output_transfer(bt709[i]) };
		CFDictionaryRef row = CFDictionaryCreate(NULL, keys, values, 3,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (!row) { CFRelease(info); return NULL; }
		CFDictionarySetValue(info, output_key(i), row);
		CFRelease(row);
	}
	return info;
}

static bool
color_value_is(CFDictionaryRef d, CFStringRef key, CFStringRef expected)
{
	CFTypeRef v = CFDictionaryGetValue(d, key);
	return v && CFGetTypeID(v) == CFStringGetTypeID() && CFEqual(v, expected);
}

static OSStatus
output_color_info_set(struct stream *s, CFTypeRef value)
{
	if (value && CFGetTypeID(value) != CFDictionaryGetTypeID()) return ERR_PARAM;
	CFDictionaryRef info = value;
	bool bt709[OUTPUTS] = { false, false, true }; /* null or absent output resets to native default */
	CFIndex known = 0;
	for (unsigned i = 0; info && i < OUTPUTS; ++i) {
		CFTypeRef entry = CFDictionaryGetValue(info, output_key(i));
		if (!entry) continue;
		++known;
		if (CFGetTypeID(entry) != CFDictionaryGetTypeID()) return ERR_PARAM;
		CFDictionaryRef row = entry;
		if (CFDictionaryGetCount(row) != 3 ||
		    !color_value_is(row, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2) ||
		    !color_value_is(row, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4))
			return ERR_UNSUPPORTED;
		bt709[i] = color_value_is(row, kCVImageBufferTransferFunctionKey, output_transfer(true));
		if (!bt709[i] && !color_value_is(row, kCVImageBufferTransferFunctionKey, output_transfer(false)))
			return ERR_UNSUPPORTED;
	}
	if (info && known != CFDictionaryGetCount(info)) return ERR_UNSUPPORTED;

	/* Reject active callback reentry or a saturated revision without
	 * altering any output. An old rendered frame can never cross the
	 * negotiated colour boundary, even when its pool hasn't changed. */
	pthread_mutex_lock(&s->lock);
	for (unsigned i = 0; i < OUTPUTS; ++i) {
		if (bt709[i] != s->out[i].bt709 &&
		    (s->callback_active || s->out[i].revision == UINT64_MAX)) {
			pthread_mutex_unlock(&s->lock);
			return ERR_NOT_AVAILABLE;
		}
	}
	for (unsigned i = 0; i < OUTPUTS; ++i) {
		if (bt709[i] != s->out[i].bt709) {
			s->out[i].bt709 = bt709[i];
			++s->out[i].revision;
		}
	}
	pthread_mutex_unlock(&s->lock);
	return 0;
}
#endif

static bool
handler_is_block(CFTypeRef handler)
{
	Class cls = object_getClass((id)handler);

	return cls != Nil && (cls == block_class[0] || cls == block_class[1] || cls == block_class[2]);
}

/* Prepare the whole known-output transaction before its sole state mutation. Destructors run unlocked. */
static OSStatus
outputs_set(struct stream *s, CFStringRef key, CFTypeRef value)
{
	bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");
	bool touched[OUTPUTS] = { false }, next_enabled[OUTPUTS] = { false };
	CFDictionaryRef next_config[OUTPUTS] = { NULL }, old_config[OUTPUTS] = { NULL };
	void *next_handler[OUTPUTS] = { NULL }, *old_handler[OUTPUTS] = { NULL };
	CVPixelBufferRef release[OUTPUTS][HELD] = { { NULL } };
	OSStatus result = ERR_PARAM;

	if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) return ERR_PARAM;
	for (unsigned i = 0; i < OUTPUTS; i++) {
		CFTypeRef item = CFDictionaryGetValue(value, output_key(i));

		if (item == NULL) continue;
		touched[i] = true;
		if (configs) {
			if (item == kCFNull) continue;
			if (CFGetTypeID(item) != CFDictionaryGetTypeID()) goto done;
			next_config[i] = CFDictionaryCreateCopy(NULL, item);
			if (next_config[i] == NULL) { result = ERR_NOT_AVAILABLE; goto done; }
		} else if (enabled) {
			int64_t on;

			if (CFGetTypeID(item) == CFBooleanGetTypeID()) on = CFBooleanGetValue(item);
			else if (CFGetTypeID(item) != CFNumberGetTypeID() || !CFNumberGetValue(item, kCFNumberSInt64Type, &on)) goto done;
			next_enabled[i] = on != 0;
		} else {
			if (item == kCFNull) continue;
			if (CFGetTypeID(item) != CFDictionaryGetTypeID()) goto done;
			CFTypeRef handler = CFDictionaryGetValue(item, CFSTR("PixelBufferHandler"));

			if (handler == NULL || handler == kCFNull) continue;
			if (!handler_is_block(handler)) goto done;
			next_handler[i] = Block_copy((void *)handler);
			if (next_handler[i] == NULL) { result = ERR_NOT_AVAILABLE; goto done; }
		}
	}
	pthread_mutex_lock(&s->lock);
	/* No caller, including a synchronous handler reentry, may replace a currently admitted graph context. */
	if (s->callback_active) {
		result = ERR_NOT_AVAILABLE;
		pthread_mutex_unlock(&s->lock);
		goto done;
	}
	for (unsigned i = 0; i < OUTPUTS; i++) {
		if (touched[i] && s->out[i].revision == UINT64_MAX) {
			result = ERR_NOT_AVAILABLE;
			pthread_mutex_unlock(&s->lock);
			goto done;
		}
	}
	for (unsigned i = 0; i < OUTPUTS; i++) {
		struct output *out = &s->out[i];

		if (!touched[i]) continue;
		out->revision++;
		if (configs) {
			old_config[i] = out->config;
			out->config = next_config[i];
			next_config[i] = NULL;
			detach_held(out, release[i]);
		} else if (enabled) {
			out->enabled = next_enabled[i];
			out->enabled_known = true;
			if (!out->enabled) detach_held(out, release[i]);
		} else {
			old_handler[i] = out->handler;
			detach_held(out, release[i]);
			out->handler = next_handler[i];
			next_handler[i] = NULL;
		}
	}
	pthread_mutex_unlock(&s->lock);
	result = 0;
done:
	for (unsigned i = 0; i < OUTPUTS; i++) {
		if (next_config[i] != NULL) CFRelease(next_config[i]);
		if (old_config[i] != NULL) CFRelease(old_config[i]);
		if (next_handler[i] != NULL) Block_release(next_handler[i]);
		if (old_handler[i] != NULL) Block_release(old_handler[i]);
		for (unsigned h = 0; h < HELD; h++) if (release[i][h] != NULL) CVPixelBufferRelease(release[i][h]);
	}
	return result;
}

/* The D421 profile's BackWide device (plist autoFocusPositionSensorMode 8). */
static bool
stream_is_back_wide(const struct stream *s)
{
	return s->camera != NULL && s->camera->sensor == PLJ110_CAMERA_BACK;
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "CameraViewMatrix")) {
		/* Identity extrinsics: each physical camera is its own world origin
		 * (exclusive switching, no fusion). BWInvertRowMajorViewMatrixData
		 * copies exactly [data length] bytes into a 3x4 float buffer. */
		static const float view[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
		value = CFDataCreate(NULL, (const UInt8 *)view, sizeof(view));
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Sony / OPPO"));
	} else if (key_is(key, "ModuleInfo")) {
		/*
		 * kFigCaptureStreamProperty_ModuleInfo. FigCaptureCameraParameters formats its "sensorID"
		 * (kFigCapturePropertyValue_SensorID, lower-case s; "SensorID" is the metadata key) as
		 * "0x%04x" and looks it up in CMCapture.framework/D22/CameraSetup.plist
		 * TuningParameters/<PortType>/<id>. Without it the per-sensor dictionary is nil, BWVISNode
		 * (Live Photo stabilisation, D22 12MP: IrisVideoStabilizationSupported) returns nil and the
		 * graph fails with -12780 (diag19). Same role as the Android HAL's module ID -> tuning lookup.
		 * D22 ids: PortTypeBack 0x0343, PortTypeFront 0x0354.
		 */
		CFMutableDictionaryRef info = (CFMutableDictionaryRef)new_dict();
#ifdef PLJ110_D93_GRAPH
		bool front = CFEqual(s->port, CFSTR("PortTypeFront"));
		bool tele = CFEqual(s->port, CFSTR("PortTypeBackTelephoto"));
		bool uw = CFEqual(s->port, CFSTR("PortTypeBackSuperWide"));
		if (cmcapture_uses_d421()) {
			put(info, "sensorID", number_i(front ? 0x0514 : tele ? 0x0356 : uw ? 0x0372 : 0x0503));
			put(info, "ModuleLensID", number_i(1));
			if (!front && !uw) {
				put(info, "ModuleFocusID", number_i(1));
				put(info, "ModuleActuatorID", number_i(1));
				put(info, "ModuleIntegratorID", number_i(1));
			}
		} else {
			put(info, "sensorID", number_i(front ? 0x0714 : tele ? 0x0913 : uw ? 0x0724 : 0x0903));
			put(info, "ModuleLensID", number_i(0));
			put(info, "ModuleFocusID", number_i(0));
			put(info, "ModuleActuatorID", number_i(0));
			put(info, "ModuleIntegratorID", number_i(0));
		}
#else
		bool front = CFEqual(s->port, CFSTR("PortTypeFront"));
		put(info, "sensorID", number_i(front ? 0x0354 : 0x0343)); /* kFigCapturePropertyValue_SensorID */
		/*
		 * _FigMotionGetCameraCharacterizationData picks FocalLengthCharacterization by module ids.
		 * Without ModuleFocusID/ModuleActuatorID it takes the LensID path and reads "LensCoefficient";
		 * D22 back/tele entries only have "LensCoefficients" -> -12783 (diag21). Back/tele: ids that
		 * match entry 0 (LensID 1, ActuatorID 1, IntegratorID 1) via the ModuleInfo path. Front: its
		 * single LensID entry. Apple calibration, not the OPPO module's: focus/motion estimates only.
		 */
		put(info, "ModuleLensID", number_i(1));
		if (!front) {
			put(info, "ModuleFocusID", number_i(1));
			put(info, "ModuleActuatorID", number_i(1));
			put(info, "ModuleIntegratorID", number_i(1));
		}
#endif
		value = info;
		say_once("stream: ModuleInfo given", key, value);
	} else if (key_is(key, "OpticalCenter")) {
		CFMutableDictionaryRef oc = (CFMutableDictionaryRef)new_dict();
		put(oc, "X", number_f(2112.0));
		put(oc, "Y", number_f(1512.0));
		value = oc;
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "MaximumAllowedFrameRate")) {
		value = number_f(s->allowed_fps);
	} else if (key_is(key, "VideoRecordingInProgress")) {
		value = CFRetain(s->recording ? kCFBooleanTrue : kCFBooleanFalse);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "ExposureBias")) {
		value = number_f(0);
	} else if (key_is(key, "TorchLevel")) {
#ifdef PLJ110_D93_GRAPH
		if (!CFEqual(s->port, port_back)) return ERR_NOT_AVAILABLE;
		struct plj110_torch_status torch_status;
		pthread_mutex_lock(&s->lock);
		int torch_err = plj110_torch_status_read(s->torch_writer.fd >= 0 ? &s->torch_writer : NULL, &torch_status);
		pthread_mutex_unlock(&s->lock);
		value = number_f(torch_err ? 0.0 : (double)torch_status.level / 1000.0);
#else
		value = number_f(0);
#endif
#ifdef PLJ110_D93_GRAPH
	} else if (key_is(key, "TorchActive")) {
		if (!CFEqual(s->port, port_back)) return ERR_NOT_AVAILABLE;
		struct plj110_torch_status torch_status;
		pthread_mutex_lock(&s->lock);
		int torch_err = plj110_torch_status_read(s->torch_writer.fd >= 0 ? &s->torch_writer : NULL, &torch_status);
		pthread_mutex_unlock(&s->lock);
		bool active = !torch_err && (torch_status.flags & PLJ110_TORCH_READY) && torch_status.level > 0;
		value = CFRetain(active ? kCFBooleanTrue : kCFBooleanFalse);
	} else if (key_is(key, "TorchOverheated")) {
		if (!CFEqual(s->port, port_back)) return ERR_NOT_AVAILABLE;
		struct plj110_torch_status torch_status;
		pthread_mutex_lock(&s->lock);
		int torch_err = plj110_torch_status_read(s->torch_writer.fd >= 0 ? &s->torch_writer : NULL, &torch_status);
		pthread_mutex_unlock(&s->lock);
		bool overheated = !torch_err && (torch_status.flags & PLJ110_TORCH_LATCHED) != 0;
		value = CFRetain(overheated ? kCFBooleanTrue : kCFBooleanFalse);
	} else if (key_is(key, "LowCurrentTorchEnabled")) {
		if (!CFEqual(s->port, port_back)) return ERR_NOT_AVAILABLE;
		value = CFRetain(kCFBooleanFalse);
#endif
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
#ifdef PLJ110_D93_GRAPH
		value = output_color_info_copy(s);
		if (!value) return ERR_NOT_AVAILABLE;
#else
		pthread_mutex_lock(&s->lock);
		value = s->colour_info != NULL ? CFRetain(s->colour_info) : new_dict();
		pthread_mutex_unlock(&s->lock);
#endif
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "FlashMode")) {
		value = CFRetain(flash_off);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation")) {
		value = number_i(0);
	} else if (key_is(key, "AutoFocusPositionSensorMode")) {
		value = number_i(stream_is_back_wide(s) ? 8 : 0);
	} else if (key_is(key, "HasAutoFocusPositionSensor")) {
		value = CFRetain(stream_is_back_wide(s) ? kCFBooleanTrue : kCFBooleanFalse);
	} else if (key_is(key, "TimeMachinePTSRange")) {
		/* No frame ring is kept: the range covers the newest delivered frame. */
		uint64_t last = 0;
		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) if (s->out[i].last_pts_units > last) last = s->out[i].last_pts_units;
		pthread_mutex_unlock(&s->lock);
		CMTimeRange range = last ? CMTimeRangeMake(CMClockMakeHostTimeFromSystemUnits(last), CMTimeMake(1, 30))
		    : kCMTimeRangeInvalid;
		value = CMTimeRangeCopyAsDictionary(range, NULL);
		if (value == NULL) return ERR_NOT_AVAILABLE;
		say_once("stream: answered", key, value);
	} else if (key_is(key, "HighCurrentTorchEnabled") ||
	    key_is(key, "DeferAdditionOfAttachments")) {
		value = CFRetain(kCFBooleanFalse);
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus torch_set(struct stream *s, CFTypeRef value);

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

/* AFWindowParams: the first window, as fractions of the frame; none (or not one) is the middle */
static void
af_window(struct stream *s, CFTypeRef value)
{
	CFDictionaryRef w = NULL;
	double x0, y0, width, height;

	if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) > 0) {
		w = CFArrayGetValueAtIndex(value, 0);
	}
	if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID() || (width = dict_number(w, "width", 0)) <= 0 ||
	    (height = dict_number(w, "height", 0)) <= 0) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		return;
	}
	x0 = dict_number(w, "hStart", 0) / 1000;
	y0 = dict_number(w, "vStart", 0) / 1000;
	width /= 1000;
	height /= 1000;
	/* (at least a tenth of the frame each way, about the middle of what was asked) */
	if (width < 0.1) {
		x0 -= (0.1 - width) / 2;
		width = 0.1;
	}
	if (height < 0.1) {
		y0 -= (0.1 - height) / 2;
		height = 0.1;
	}
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (!value || CFGetTypeID(value) != CFNumberGetTypeID() ||
		    !CFNumberGetValue(value, kCFNumberSInt64Type, &i)) return ERR_PARAM;
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		s->format_index = (int)i;
		say("stream: format %lld", (long long)i);
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		if (!isfinite(zoom)) return ERR_PARAM;
        double minimum=s->camera->sensor==PLJ110_CAMERA_BACK &&
            (s->ready_mask&(1u<<PLJ110_CAMERA_ULTRAWIDE))?0.6:1;
        zoom = zoom < minimum ? minimum : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
		pthread_mutex_lock(&s->lock);
		bool switches = s->running && stream_lens(s, (float)zoom).sensor != s->physical_sensor;
		pthread_mutex_unlock(&s->lock);
		if (switches) {
			uint32_t remaining = 0;
			if (plj110_camera_switch_remaining(&remaining)) return ERR_NOT_AVAILABLE;
			if (!remaining) return ERR_UNSUPPORTED; /* preserve old zoom/stream/recording */
		}
		pthread_mutex_lock(&s->lock);
		float old_zoom = s->zoom;
		s->zoom = (float)zoom;
		pthread_mutex_unlock(&s->lock);
		if (fabs(zoom - old_zoom) >= 0.25 || (zoom == 1) != (old_zoom == 1)) {
			say("stream: zoom %.2fx", zoom);
		}
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate") || key_is(key, "MaximumAllowedFrameRate")) {
		double fps = 0;

		if (value == NULL || CFGetTypeID(value) != CFNumberGetTypeID() ||
		    !CFNumberGetValue(value, kCFNumberDoubleType, &fps) || !isfinite(fps)) return ERR_PARAM;
		bool minimum = key_is(key, "MinimumFrameRate"), allowed = key_is(key, "MaximumAllowedFrameRate");
		const double property_max_fps = stream_format_max_fps(s);
		if (allowed && fps == 0) fps = property_max_fps;
		if (fps < PLJ110_CAMERA_MIN_FRAME_RATE || fps > property_max_fps) return ERR_UNSUPPORTED;
		pthread_mutex_lock(&s->lock);
		/* These scalars do not replace/retire graph storage. Reconfiguration
		 * after Stop (before the next Begin) and callback reentry are safe. */
		if ((minimum && fps > s->max_fps) || (!minimum && !allowed && fps < s->min_fps)) {
			pthread_mutex_unlock(&s->lock);
			return ERR_PARAM;
		}
		if (allowed) s->allowed_fps = fps;
		else if (minimum) s->min_fps = fps;
		else s->max_fps = fps;
		pthread_mutex_unlock(&s->lock);
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "VideoRecordingInProgress")) {
		if (value == NULL || CFGetTypeID(value) != CFBooleanGetTypeID()) return ERR_PARAM;
		bool recording = CFBooleanGetValue(value);
		pthread_mutex_lock(&s->lock);
		if (recording && atomic_load(&s->first_errno)) {
			pthread_mutex_unlock(&s->lock);
			return ERR_NOT_AVAILABLE;
		}
		s->recording = recording;
		pthread_mutex_unlock(&s->lock);
		say("video recording state=%u; graph/pools/host clock retained, software HEVC only", recording);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		say_once("stream: set", key, value);
		return outputs_set(s, key, value);
	}
	if (key_is(key, "StillImageCaptureNow")) {
		/* Validate BEFORE issuing a ticket. 20H392's coordinator attaches its current settings
		 * downstream; there is no proven driver SettingsID field to fabricate here. */
		CFDictionaryRef options;
		OSStatus status = still_options_copy(value, &options);

		if (status) return status;
		struct still_request *request = calloc(1, sizeof(*request));

		if (request == NULL) {
			CFRelease(options);
			return ERR_NOT_AVAILABLE;
		}
		request->options = options;
		pthread_mutex_lock(&s->lock);
		if (s->stopping || s->lens_switching || atomic_load(&s->first_errno) || atomic_load(&capture_retire_errno) ||
		    s->stills_wanted >= STILL_REQUEST_LIMIT || s->stills_issued == UINT64_MAX || (!s->running && s->run_epoch == UINT64_MAX)) {
			pthread_mutex_unlock(&s->lock);
			still_release(request);
			return ERR_NOT_AVAILABLE;
		}
		s->stills_wanted++;
		request->ticket = ++s->stills_issued;
		request->not_before = mach_absolute_time();
		request->run_epoch = s->running ? s->run_epoch : s->run_epoch + 1;
		if (s->stills_tail != NULL) s->stills_tail->next = request;
		else s->stills_head = request;
		s->stills_tail = request;
		pthread_mutex_unlock(&s->lock);
		say_once("stream: an ordinary photograph asked for", key, NULL);
		return 0;
	}
	if (key_is(key, "FlashMode")) {
		if (value == NULL || CFGetTypeID(value) != CFStringGetTypeID()) return ERR_PARAM;
		if (!CFEqual(value, flash_off)) return ERR_UNSUPPORTED;
		return 0; /* Explicit OFF only. No physical shutter-flash capability is advertised. */
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
#ifdef PLJ110_D93_GRAPH
		return output_color_info_set(s, value);
#else
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
#endif
	}
	if (key_is(key, "TorchLevel")) {
		return torch_set(s, value);
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * Camera.app's tap: AutoFocusMode "AutoFocusModeWeightedSum", AFWindowParams an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame (the first window is
		 * the one taken here; an empty value is the middle), then AutoFocusNow (true). LockAFNow
		 * keeps the lens where it is until focus is asked for again.
		 */
		if (!key_is(key, "AFWindowParams") || (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() &&
		    CFArrayGetCount(value) > 0)) {
			say_value("stream: focus:", key, value);        /* (an empty window, the middle: often, unsaid) */
		}
		pthread_mutex_lock(&s->lock);
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value);
		} else if (key_is(key, "LockAFNow")) {
			s->af_locked = true;
		} else if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
		    key_is(key, "PeakTrackingFocusNow")) {
			s->af_locked = false;
			s->af_now = true;
		}
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/* the flashlight: TorchLevel (0 to 1) as thousandths to the kernel's /dev/plj110-torch (torch=3) */
#ifdef PLJ110_D93_GRAPH
static int
torch_close_locked(struct stream *s)
{
	if (s->torch_writer.fd < 0) return 0;
	int error = plj110_torch_write_checked(&s->torch_writer, 0, NULL);
	if (close(s->torch_writer.fd) && !error) error = errno;
	s->torch_writer = (struct PLJ110Torch27){ .fd = -1 };
	return error;
}
#endif

static OSStatus
torch_set(struct stream *s, CFTypeRef value)
{
#ifdef PLJ110_D93_GRAPH
	if (!CFEqual(s->port, port_back)) return ERR_UNSUPPORTED;
	if (value == NULL || CFGetTypeID(value) != CFNumberGetTypeID()) return ERR_PARAM;
	double requested = 0.0;
	if (!CFNumberGetValue(value, kCFNumberDoubleType, &requested) ||
	    !isfinite(requested) || requested < 0.0 || requested > 1.0) return ERR_PARAM;
	uint32_t level = (uint32_t)lround(requested * 1000.0);
	if (requested > 0.0 && level == 0) level = 1;
	pthread_mutex_lock(&s->lock);
	int error = 0;
	struct plj110_torch_status torch_status = { 0 };
	if (level == 0) {
		error = torch_close_locked(s);
	} else {
		if (s->torch_writer.fd < 0) {
			int fd = open(PLJ110_TORCH_DEVICE, O_WRONLY | O_CLOEXEC);
			if (fd < 0) error = errno;
			else s->torch_writer = (struct PLJ110Torch27){ .fd = fd };
		}
		if (!error) {
			error = plj110_torch_write_checked(&s->torch_writer, level, &torch_status);
			if (error) {
				int stop_error = torch_close_locked(s);
				if (stop_error) error = stop_error;
			}
		}
	}
	pthread_mutex_unlock(&s->lock);
	say("torch: requested=%.3f level=%u confirmed=%u errno=%d",
	    requested, level, torch_status.level, error);
	return error ? ERR_NOT_AVAILABLE : 0;
#else
    (void)s; (void)value;
    /* Keep the separately gated PLJ110 flashlight bridge; no simulated success. */
    return ERR_UNSUPPORTED;
#endif
}

/* ---- the frames ------------------------------------------------------------------------------------- */

struct render_job {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	uint8_t *y, *uv;
	size_t y_stride, uv_stride;
	uint32_t format, width, height, pieces;
	bool full_bayer;                /* every pixel of the sensor, for both NV12 and BGRA */
	_Atomic bool failed;
};

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	/* Partition pairs, not rounded row ranges: short/odd BGRA heights never leave gaps or overlap. */
	uint32_t pairs = (j->height + 1) / 2;
	uint32_t first = (uint32_t)(i * pairs / j->pieces) * 2;
	uint32_t end = (uint32_t)((i + 1) * pairs / j->pieces) * 2;
	bool ok;

	if (end > j->height) end = j->height;
	if (first >= end || atomic_load_explicit(&j->failed, memory_order_relaxed)) return;
	if (j->format == PF_BGRA) {
		ok = j->full_bayer ? isp_render_still_bgra(j->isp, j->f, j->raw, j->y, j->y_stride, j->width, j->height, first, end) :
		    isp_render_bgra(j->isp, j->f, j->raw, j->y, j->y_stride, j->width, j->height, first, end);
	} else if (j->full_bayer) {
		ok = isp_render_still_nv12(j->isp, j->f, j->raw, j->y, j->y_stride, j->uv, j->uv_stride,
		    j->width, j->height, first, end, j->format == PF_420V);
	} else {
		ok = isp_render_nv12(j->isp, j->f, j->raw, j->y, j->y_stride, j->uv, j->uv_stride,
		    j->width, j->height, first, end, j->format == PF_420V);
	}
	if (!ok) atomic_store_explicit(&j->failed, true, memory_order_relaxed);
}

struct output_snapshot {
	CFDictionaryRef config;
	CFDictionaryRef still_options;
	void *handler, *handler_identity;
	const char *name;
	uint64_t revision, run_epoch, still_ticket;
	unsigned slot;
	bool still;
#ifdef PLJ110_D93_GRAPH
	bool bt709;
#endif
};

/* Caller holds s->lock. Config is immutable and the registered handler has already been Block_copy'd. */
static bool
snapshot_current(struct stream *s, const struct output_snapshot *snapshot)
{
	struct output *out = &s->out[snapshot->slot];

	return s->run_epoch == snapshot->run_epoch && out->revision == snapshot->revision &&
	    out->config == snapshot->config && out->handler == snapshot->handler_identity &&
	    (!snapshot->still || (s->stills_head != NULL && s->stills_head->options == snapshot->still_options));
}

static bool
snapshot_take(struct stream *s, unsigned slot, uint64_t sof_time, struct output_snapshot *snapshot)
{
	struct output *out = &s->out[slot];
	bool still = slot == 2;

	/* SOF is an IRQ observation, not an exposure-start timestamp. Reject a
	 * frame already observed before shutter; never estimate SOF from DONE. */
	pthread_mutex_lock(&s->lock);
	if (!s->running || !s->graph_running || out->config == NULL || out->handler == NULL ||
	    !(out->enabled || (slot == 0 && !out->enabled_known)) ||
	    (still && (s->stills_wanted == 0 || s->stills_head == NULL || s->stills_head->run_epoch != s->run_epoch ||
	    sof_time < s->stills_head->not_before))) {
		pthread_mutex_unlock(&s->lock);
		return false;
	}
	*snapshot = (struct output_snapshot){ .config = CFRetain(out->config), .handler = Block_copy(out->handler),
	    .still_options = still ? CFRetain(s->stills_head->options) : NULL,
	    .handler_identity = out->handler, .name = out->name, .revision = out->revision, .run_epoch = s->run_epoch,
	    .still_ticket = still ? s->stills_head->ticket : 0, .slot = slot, .still = still };
#ifdef PLJ110_D93_GRAPH
	snapshot->bt709 = out->bt709;
#endif
	pthread_mutex_unlock(&s->lock);
	if (snapshot->handler == NULL) {
		if (snapshot->still_options != NULL) CFRelease(snapshot->still_options);
		CFRelease(snapshot->config);
		*snapshot = (struct output_snapshot){ 0 };
		return false;
	}
	return true;
}

static void
snapshot_release(struct output_snapshot *snapshot)
{
	if (snapshot->handler != NULL) Block_release(snapshot->handler);
	if (snapshot->config != NULL) CFRelease(snapshot->config);
	if (snapshot->still_options != NULL) CFRelease(snapshot->still_options);
}

static void
snapshot_bad_shape(struct stream *s, const struct output_snapshot *snapshot, const char *reason)
{
	pthread_mutex_lock(&s->lock);
	bool say_shape = snapshot_current(s, snapshot) && !s->out[snapshot->slot].said_shape;

	if (say_shape) s->out[snapshot->slot].said_shape = true;
	pthread_mutex_unlock(&s->lock);
	if (say_shape) say("%s: %s", snapshot->name, reason);
}

static CVPixelBufferRef
output_buffer(struct stream *s, const struct output_snapshot *snapshot)
{
	CFTypeRef value = CFDictionaryGetValue(snapshot->config, CFSTR("BufferPool"));
	CVPixelBufferRef pb = NULL;

	if (value == NULL || CFGetTypeID(value) != CVPixelBufferPoolGetTypeID()) {
		snapshot_bad_shape(s, snapshot, "no actual buffer pool in this configuration");
		return NULL;
	}
	/* Only the graph's exact, retained pool is used. No CoreVideo API or destructor holds the output mutex. */
	for (unsigned i = 0; i <= HELD; i++) {
		CVReturn result = CVPixelBufferPoolCreatePixelBuffer(NULL, (CVPixelBufferPoolRef)value, &pb);

		if (result == kCVReturnSuccess && pb != NULL) break;
		if (pb != NULL) CVPixelBufferRelease(pb);
		pb = NULL;
		if (i == HELD) break;
		CVPixelBufferRef oldest = NULL;
		bool say_pool = false;

		pthread_mutex_lock(&s->lock);
		if (snapshot_current(s, snapshot)) {
			struct output *out = &s->out[snapshot->slot];
			unsigned index = (out->held_next + i) % HELD;

			oldest = out->held[index];
			out->held[index] = NULL;
			say_pool = !out->said_pool;
			out->said_pool = true;
		}
		pthread_mutex_unlock(&s->lock);
		if (oldest != NULL) CVPixelBufferRelease(oldest);
		if (say_pool) say("%s: buffer pool backpressure; fewer old pictures retained", snapshot->name);
	}
	if (pb == NULL) {
		uint64_t refused = 0;

		pthread_mutex_lock(&s->lock);
		if (snapshot_current(s, snapshot)) refused = ++s->out[snapshot->slot].refused;
		pthread_mutex_unlock(&s->lock);
		if (refused == 1 || (refused != 0 && refused % 300 == 0))
			say("%s: graph pool has no buffer (%llu frames)", snapshot->name, (unsigned long long)refused);
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

static void
detach_held(struct output *out, CVPixelBufferRef release[HELD])
{
	for (unsigned i = 0; i < HELD; i++) {
		release[i] = out->held[i];
		out->held[i] = NULL;
	}
	out->held_next = 0;
}

/* Finalize only: no other reference can be changing this storage. */
static void
let_go(struct output *out)
{
	CVPixelBufferRef release[HELD];

	detach_held(out, release);
	for (unsigned i = 0; i < HELD; i++) if (release[i] != NULL) CVPixelBufferRelease(release[i]);
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (m != NULL && md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

static bool
metadata_time(CFTypeRef metadata, CFStringRef port, CMTime *pts)
{
	if (md_attachment == NULL || md_key[MD_PORT] == NULL || md_key[MD_PTS] == NULL || metadata == NULL ||
	    CFGetTypeID(metadata) != CFDictionaryGetTypeID()) return false;
	CFTypeRef own_port = CFDictionaryGetValue(metadata, md_key[MD_PORT]);
	CFTypeRef stamp = CFDictionaryGetValue(metadata, md_key[MD_PTS]);

	if (own_port == NULL || !CFEqual(own_port, port) || stamp == NULL || CFGetTypeID(stamp) != CFDictionaryGetTypeID())
		return false;
	*pts = CMTimeMakeFromDictionary(stamp);
	return CMTIME_IS_NUMERIC(*pts);
}

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st, CFStringRef port,float applied_zoom,int af_status,bool af_locked)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* ISP8s keeps the request's SOF timestamp through buffer completion.
	 * Use our same-frame IRQ observation, not DONE latency or an exposure estimate. */
	CMTime frame_pts = CMClockMakeHostTimeFromSystemUnits(hakios_camera_sof_time(f));
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
	if (m == NULL) return NULL;
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(frame_pts, NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_SENSOR_DGAIN, number_i(256));
	md_put(m, MD_ISO_BASE, number_f(100)); /* OPPO tuning_iso_base, not D22's 32. */
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	md_put(m, MD_SNR, number_f(40 - 10 * log10(total < 1 ? 1 : total)));
	/* AFStatus 2 = coarse scan (see BWFrameStatistics note above); the
	 * contrast loop reports 2 while searching, 0 settled/watching. */
	md_put(m, MD_AF_STATUS, number_i(af_status));
	md_put(m, MD_FOCUSING, number_i(af_status ? 1 : 0));
	md_put(m, MD_AE_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AE_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AWB_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AWB_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(af_locked ? kCFBooleanTrue : kCFBooleanFalse));
	/*
	 * The zoom the picture was made with: the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
    /* Report the actual applied global zoom, not just this lens's crop.
     * At3x tele uses1x crop; reporting1 would make the graph crop again. */
	md_put(m, MD_ZOOM, number_f(applied_zoom));
	CMTime pts;

	if (!metadata_time(m, port, &pts) || CMTimeCompare(pts, frame_pts) != 0) {
		CFRelease(m);
		return NULL;
	}
	return m;
}

/* Entire row pitches must be within the locked allocation, without plane overlap or arithmetic wrap. */
static bool
buffer_span(const void *base, size_t bytes, const void *plane, size_t stride, size_t row_bytes, uint32_t rows, size_t *span)
{
	uintptr_t begin = (uintptr_t)base, at = (uintptr_t)plane;

	if (base == NULL || plane == NULL || bytes == 0 || rows == 0 || begin > UINTPTR_MAX - bytes ||
	    stride < row_bytes || stride > SIZE_MAX / rows) return false;
	*span = stride * rows;
	return at >= begin && at <= begin + bytes && *span <= begin + bytes - at;
}

static bool
buffer_layout(CVPixelBufferRef pb, struct render_job *job)
{
	size_t width = CVPixelBufferGetWidth(pb), height = CVPixelBufferGetHeight(pb);
	void *base = CVPixelBufferGetBaseAddress(pb);
	size_t bytes = CVPixelBufferGetDataSize(pb), y_bytes, uv_bytes;

	if (width == 0 || width > 8192 || height == 0 || height > 8192) return false;
	job->width = (uint32_t)width;
	job->height = (uint32_t)height;
	job->format = CVPixelBufferGetPixelFormatType(pb);
	if (base == NULL) {
		/* A planar buffer may have no combined CV base; accept only an actual IOSurface allocation. */
		IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);

		if (surface == NULL) return false;
		base = IOSurfaceGetBaseAddress(surface);
		bytes = IOSurfaceGetAllocSize(surface);
	}
	if (job->format == PF_BGRA) {
		if (CVPixelBufferIsPlanar(pb) || CVPixelBufferGetPlaneCount(pb) != 0) return false;
		job->y = CVPixelBufferGetBaseAddress(pb);
		job->y_stride = CVPixelBufferGetBytesPerRow(pb);
		return buffer_span(base, bytes, job->y, job->y_stride, width * 4, job->height, &y_bytes);
	}
	if ((job->format != PF_420F && job->format != PF_420V) || ((width | height) & 1u) ||
	    !CVPixelBufferIsPlanar(pb) || CVPixelBufferGetPlaneCount(pb) != 2 ||
	    CVPixelBufferGetWidthOfPlane(pb, 0) != width || CVPixelBufferGetHeightOfPlane(pb, 0) != height ||
	    CVPixelBufferGetWidthOfPlane(pb, 1) != width / 2 || CVPixelBufferGetHeightOfPlane(pb, 1) != height / 2) return false;
	job->y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
	job->uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	job->y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
	job->uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	if (!buffer_span(base, bytes, job->y, job->y_stride, width, job->height, &y_bytes) ||
	    !buffer_span(base, bytes, job->uv, job->uv_stride, width, job->height / 2, &uv_bytes)) return false;
	return (uintptr_t)job->y + y_bytes <= (uintptr_t)job->uv || (uintptr_t)job->uv + uv_bytes <= (uintptr_t)job->y;
}

enum delivery_fault {
	DELIVERY_METADATA_TIME, DELIVERY_PIXEL_LOCK, DELIVERY_RENDER,
	DELIVERY_PIXEL_UNLOCK, DELIVERY_METADATA_COPY, DELIVERY_METADATA_ATTACH
};

static bool
report_delivery_fault(unsigned *reported, const struct output_snapshot *snapshot,
    const struct hakios_camera_frame *f, enum delivery_fault fault, const char *step, CVReturn cv)
{
	unsigned bit = 1u << fault;

	if (!(*reported & bit)) {
		*reported |= bit;
		if (fault == DELIVERY_PIXEL_LOCK || fault == DELIVERY_PIXEL_UNLOCK) {
			say("%s: frame %llu sensor=%u delivery failed step=%s cv=%d", snapshot->name,
			    (unsigned long long)f->sequence, f->sensor, step, cv);
		} else {
			say("%s: frame %llu sensor=%u delivery failed step=%s", snapshot->name,
			    (unsigned long long)f->sequence, f->sensor, step);
		}
	}
	return false;
}

#ifdef PLJ110_D93_GRAPH
static uint8_t bt709_gamma[sizeof(((struct isp *)0)->gamma)];
static pthread_once_t bt709_gamma_once = PTHREAD_ONCE_INIT;

static void
prepare_bt709_gamma(void)
{
	isp_fill_tuned_transfer(bt709_gamma, true);
}
#endif

static bool
deliver(struct stream *s, const struct output_snapshot *snapshot, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata, unsigned *reported)
{
	CMTime pts;
	uint64_t sof_time = hakios_camera_sof_time(f);
	CVPixelBufferRef pb;
	struct render_job job = { .isp = isp, .f = f, .raw = raw, .pieces = 8,
	    .full_bayer = snapshot->still };

	if (!metadata_time(metadata, s->port, &pts) ||
	    CMTimeCompare(pts, CMClockMakeHostTimeFromSystemUnits(sof_time)) != 0)
		return report_delivery_fault(reported, snapshot, f, DELIVERY_METADATA_TIME, "metadata-time", 0);
	wd_mark("deliver:buffer");
	pb = output_buffer(s, snapshot);
	if (pb == NULL) {
		return false;
	}
	CVReturn locked = CVPixelBufferLockBaseAddress(pb, 0);
	if (locked != kCVReturnSuccess) {
		CVPixelBufferRelease(pb);
		return report_delivery_fault(reported, snapshot, f, DELIVERY_PIXEL_LOCK, "pixel-lock", locked);
	}
	if (!buffer_layout(pb, &job)) {
		snapshot_bad_shape(s, snapshot, "unsupported/invalid locked pixel buffer layout");
		(void)CVPixelBufferUnlockBaseAddress(pb, 0);
		CVPixelBufferRelease(pb);
		return false;
	}
#ifdef PLJ110_D93_GRAPH
	if (job.width > f->width || job.height > f->height) {
		snapshot_bad_shape(s, snapshot, "output exceeds the active RAW dimensions");
		(void)CVPixelBufferUnlockBaseAddress(pb, 0);
		CVPixelBufferRelease(pb);
		return false;
	}
	/* A 3840-wide video must not enlarge the half-size preview image. */
	if (job.width >= 3840 || job.height >= 2160) job.full_bayer = true;
#endif
	uint64_t began = mach_absolute_time();

#ifdef PLJ110_D93_GRAPH
	struct isp bt709_isp;
	if (snapshot->bt709) {
		pthread_once(&bt709_gamma_once, prepare_bt709_gamma);
		bt709_isp = *isp;
		memcpy(bt709_isp.gamma, bt709_gamma, sizeof(bt709_gamma));
		job.isp = &bt709_isp;
	}
#endif
	atomic_init(&job.failed, false);
	wd_mark("deliver:render");
	dispatch_apply_f(job.pieces, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &job, render_piece);
	CVReturn unlocked = CVPixelBufferUnlockBaseAddress(pb, 0);

	if (unlocked != kCVReturnSuccess || atomic_load_explicit(&job.failed, memory_order_relaxed)) {
		CVPixelBufferRelease(pb);
		if (unlocked != kCVReturnSuccess)
			return report_delivery_fault(reported, snapshot, f, DELIVERY_PIXEL_UNLOCK, "pixel-unlock", unlocked);
		return report_delivery_fault(reported, snapshot, f, DELIVERY_RENDER, "raw-render", 0);
	}
	uint32_t width = job.width, height = job.height, pf = job.format;

	if (snapshot->still) {
		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		say("%s: %ux%u made of every pixel in %.0f ms", snapshot->name, width, height,
		    (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6);
	}
	CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
#ifdef PLJ110_D93_GRAPH
	CFStringRef transfer = output_transfer(snapshot->bt709);
#else
	CFStringRef transfer = kCVImageBufferTransferFunction_sRGB;
#endif
	CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, transfer, kCVAttachmentMode_ShouldPropagate);

	CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

	if (m == NULL) {
		CVPixelBufferRelease(pb);
		return report_delivery_fault(reported, snapshot, f, DELIVERY_METADATA_COPY, "metadata-copy", 0);
	}
	CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
	bool attached = CVBufferGetAttachment(pb, md_attachment, NULL) == m;

	CFRelease(m);
	if (!attached) {
		CVPixelBufferRelease(pb);
		return report_delivery_fault(reported, snapshot, f, DELIVERY_METADATA_ATTACH, "metadata-attach", 0);
	}

	/* Admission binds one actual handler invocation to this exact run/configuration/request.
	 * Output mutations reject while admitted; Stop closes admission and cannot declare retirement until it is over. */
	pthread_mutex_lock(&s->lock);
	if (!s->running || !s->graph_running || s->callback_active || !snapshot_current(s, snapshot) ||
	    sof_time <= s->out[snapshot->slot].last_pts_units ||
	    (snapshot->still && (s->stills_wanted == 0 || s->stills_head == NULL ||
	    s->stills_head->ticket != snapshot->still_ticket || s->stills_consumed + 1 != snapshot->still_ticket ||
	    s->stills_head->run_epoch != snapshot->run_epoch ||
	    sof_time < s->stills_head->not_before))) {
		pthread_mutex_unlock(&s->lock);
		CVPixelBufferRelease(pb);
		return false;
	}
	s->callback_active = true;
	s->out[snapshot->slot].last_pts_units = sof_time;
	pthread_mutex_unlock(&s->lock);
	wd_mark("deliver:handler");
	((pixel_buffer_handler)snapshot->handler)(pb, pts);
	wd_mark("deliver:after-handler");
	atomic_fetch_add(&wd_frames, 1);

	CVPixelBufferRef release = NULL;
	bool keep = false, first = false;
	uint64_t photographs = 0;
	struct still_request *completed_request = NULL;

	pthread_mutex_lock(&s->lock);
	struct output *out = &s->out[snapshot->slot];

	if (!snapshot_current(s, snapshot)) {
		/* This violates the admission protocol; never debit a replacement request. */
		stream_fault(s, EPROTO);
		s->running = false;
		s->graph_running = false;
	} else {
		first = out->delivered++ == 0;
		if (snapshot->still) {
			if (s->stills_wanted == 0 || s->stills_head == NULL || s->stills_head->ticket != snapshot->still_ticket ||
			    s->stills_consumed + 1 != snapshot->still_ticket) {
				stream_fault(s, EPROTO);
				s->running = false;
				s->graph_running = false;
			} else {
				completed_request = s->stills_head;
				s->stills_head = completed_request->next;
				if (s->stills_head == NULL) s->stills_tail = NULL;
				s->stills_consumed = snapshot->still_ticket;
				s->stills_wanted--;
				photographs = ++s->stills_given;
			}
		} else if (s->running && s->graph_running) {
			/* Retain HELD pictures against preview pool reuse; swapping/releasing happens after the callback. */
			release = out->held[out->held_next];
			out->held[out->held_next] = pb;
			out->held_next = (out->held_next + 1) % HELD;
			keep = true;
		}
	}
	s->callback_active = false;
	pthread_mutex_unlock(&s->lock);
	still_release(completed_request);
	if (release != NULL) CVPixelBufferRelease(release);
	if (!keep) CVPixelBufferRelease(pb);
	if (first) say("%s: first picture given (%ux%u %c%c%c%c) PTS=SOF=%llu DONE=%llu host units",
	    snapshot->name, width, height, pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255,
	    (unsigned long long)sof_time, (unsigned long long)f->time);
	if (photographs) say("photograph given: ticket=%llu count=%llu", (unsigned long long)snapshot->still_ticket,
	    (unsigned long long)photographs);
	return true; /* actual invocation, not a graph/storage completion claim */
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct hakios_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not HAKIOS_CAMERA_NO_FOCUS:
 * the wide camera's): by contrast, as there is nothing else to go by -- the sensor's phase-detection
 * pixels are not read. A search climbs from where the lens is: a step of AF_STEP one way, on that way
 * while the middle of the picture gets sharper, back the other way if the first step was not, until
 * two steps in a row are less sharp than the sharpest (or the travel, AF_NEAR to AF_FAR, ends); then
 * around the sharpest in steps of AF_FINE, and there it stays. Each place is measured two frames after
 * the lens was told to go there (it settles in less than one). The lens is only ever moved a step at a
 * time: thrown across its travel it knocked, audibly, against its stop at 0. In focus, it stays until
 * the middle has been a good deal less sharp or quite differently lit for a second, and then until
 * the picture has kept still for a third of one: no searching while the phone is being moved.
 * A focus asked for (a tap: AutoFocusNow, on the window AFWindowParams gave) sweeps instead: the
 * lens is walked to the nearer end of its travel, then measured towards the other in steps of
 * AF_STEP until it is past the sharpest (two steps in a row well under it), then around the sharpest
 * -- it finds what was tapped however far out of focus it was, where the climb gave up on the flat
 * of the curve.
 */
enum { AF_WATCH, AF_STEADY, AF_CLIMB, AF_SWEEP, AF_FINE_SEARCH, AF_SETTLE };
#define AF_NEAR         16              /* (off the stop at 0) */
#define AF_FAR          768             /* (its module file's actuator region goes to 700; near 1023 the PM8008i's LDO5 said over-current) */
#define AF_STEP         48
#define AF_FINE         12

struct af {
	int             state;
	uint32_t        at, target;     /* where the lens was told to go; where it is going a step at a time */
	unsigned        wait;           /* frames before the next measurement */
	int             way;            /* +1 nearer, -1 further */
	bool            turned;
	unsigned        worse;          /* steps in a row less sharp than the sharpest */
	uint32_t        start, best, fine_to;
	float           best_sharpness;
	float           sharpness, level;       /* in focus: the middle's, to watch */
	float           last_sharpness, last_level;
	unsigned        unlike, steady, steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            sweep;          /* ... and the whole travel measured */
	float           sum_sharpness, sum_level;
	unsigned        measured;
};

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS };

	af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	c.a = af->at < af->target ? (af->target - af->at > AF_STEP ? af->at + AF_STEP : af->target) :
	    (af->at - af->target > AF_STEP ? af->at - AF_STEP : af->target);
	af->at = c.a;
	/*
	 * The lens settles in a few milliseconds; what is spoilt is the frame being exposed while it moved
	 * (written at a frame's end, the next one's exposure has begun): one frame let go by before a
	 * measurement, none on the way.
	 */
	af->wait = af->at == af->target ? 1 : 0;
	af->steps++;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	(void)write(device, &c, sizeof(c));
}

static void
af_frame(int device, struct af *af, const struct hakios_camera_frame *f, const uint8_t *raw, const float window[4], bool locked)
{
	float level, sharpness;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */

	if (f->focus == HAKIOS_CAMERA_NO_FOCUS && f->sensor != PLJ110_CAMERA_TELEPHOTO) {
		return;         /* front/ultrawide have no lens motor */
	}
	if (af->at == 0 && af->target == 0) {
		/* Telephoto DAC is not written at open (vendor goto_last_pos cache
		 * 511); start the search there, first FOCUS write establishes it. */
		af->at = af->target = f->focus == HAKIOS_CAMERA_NO_FOCUS ? 511 : f->focus;
	}
	if (af->wait > 0) {
		af->wait--;
		return;
	}
	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next step of a longer way) */
		return;
	}
	sharpness = isp_sharpness(f, raw, window[0], window[1], window[2], window[3], &level);
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH:
		if (locked || (af->sharpness > 0 && sharpness > af->sharpness * 0.6f && level > af->level * 0.7f &&
		    level < af->level * 1.4f)) {
			af->unlike = 0;
			return;
		}
		if (af->sharpness > 0 && ++af->unlike < 30) {
			return;
		}
		af->state = AF_STEADY;
		af->steady = 0;
		af->last_sharpness = sharpness;
		af->last_level = level;
		return;
	case AF_STEADY:
		if (fabsf(sharpness - af->last_sharpness) < 0.15f * af->last_sharpness && fabsf(level - af->last_level) < 0.1f * af->last_level) {
			af->steady++;
		} else {
			af->steady = 0;
		}
		af->last_sharpness = sharpness;
		af->last_level = level;
		if (af->steady < 10 && !af->now) {
			return;
		}
		af->now = false;
		if (af->sweep) {
			af->sweep = false;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->worse = 0;
			af->steps = 0;
			af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
			af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);     /* (walked there a step at a time) */
			return;
		}
		af->state = AF_CLIMB;
		af->best = af->start = af->at;
		af->best_sharpness = sharpness;
		af->way = af->at + AF_STEP > AF_FAR ? -1 : 1;
		af->turned = false;
		af->worse = 0;
		af->steps = 0;
		af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
		return;
	case AF_CLIMB: {
		int next = (int)af->at + af->way * AF_STEP;
		bool end = next < AF_NEAR || next > AF_FAR;

		if (sharpness > af->best_sharpness * 1.02f) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else {
			af->worse++;
		}
		if (af->worse < 2 && !end) {
			af_go(device, af, (uint32_t)next);
			return;
		}
		next = (int)af->best - af->way * AF_STEP;
		if (!af->turned && af->best == af->start && next >= AF_NEAR && next <= AF_FAR) {
			/* not sharper that way at all: the other way, from where it started */
			af->turned = true;
			af->way = -af->way;
			af->worse = 0;
			af_go(device, af, (uint32_t)next);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	}
	case AF_SWEEP:
		say("focus: sweep: %u %.4f", af->at, sharpness);
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else if (sharpness < af->best_sharpness * 0.85f) {
			af->worse++;
		}
		if (af->worse < 2 && (int)af->at + af->way * AF_STEP >= AF_NEAR && (int)af->at + af->way * AF_STEP <= AF_FAR) {
			af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	case AF_FINE_SEARCH:
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
		}
		if (af->at + AF_FINE <= af->fine_to) {
			af_go(device, af, af->at + AF_FINE);
			return;
		}
		af->state = AF_SETTLE;
		af_go(device, af, af->best);
		return;
	case AF_SETTLE:
		af->state = AF_WATCH;
		af->sharpness = sharpness;
		af->level = level;
		af->unlike = 0;
		say("focus: the lens at %u after %u moves (sharpness %.3f)", af->at, af->steps, sharpness);
		return;
	}
}

/* the sensor's colour tuning, when the image has one (fw/camera-<sensor>.isp, tools/camtuning.py) */
static void
load_tuning(struct isp *isp, uint32_t sensor)
{
    (void)sensor;
    /* Unit-row-sum linear sRGB CCM for Sony/Samsung RAW10 Bayer sensors
     * plus a subtle photographic S-curve on the sRGB LUT for richer contrast. */
    isp_set_ccm(isp, (const float[9]){
        2.05f, -0.85f, -0.20f,
       -0.30f,  1.65f, -0.35f,
        0.05f, -0.65f,  1.60f
    });
    isp_fill_tuned_transfer(isp->gamma, false);
    isp->lsc.on = false;
    say("PLJ110 RAW10: linear sRGB CCM (rich) + contrast curve enabled, no LSC");
}

static void *
worker(void *context)
{
	CMBaseObjectRef o = context;
	struct stream *s = stream_of(o);
	struct hakios_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	uint8_t *buffer = NULL;
	size_t bytes = 0, buffer_capacity = 0;
	bool need_header = true; /* re-read the frame header after a lens switch,
	                            keeping the RAW allocation for reuse */
	unsigned delivery_faults[OUTPUTS] = { 0 };
	bool said_rate_wait = false;
	unsigned graph_admission_reported = 0;
	uint32_t tuned_for = ~0u;
	float lux = -1, cct = -1;
	struct af af = { 0 };
	int device = s->camera_fd, error = 0;
    uint64_t last_sequence=0,last_time=0,last_sof=0;
#ifdef PLJ110_D93_GRAPH
    uint64_t raw_generation = 0;
#endif
    uint32_t candidate_sensor = 0;
    uint64_t candidate_since = 0, switched_at = 0, old_done = 0;
    int last_switch_direction = 0;
    /* Switch timeline probe: decision/close/open-select/seed phases, so the
     * preview freeze can be attributed instead of guessed. */
    uint64_t switch_candidate_at = 0, switch_close_began = 0;
    double switch_close_ms = 0, switch_open_ms = 0;
    unsigned seed_frames = 0;
    uint64_t last_delivered_sof = 0, old_delivered_sof = 0;
    double previous_exposure_ns = 0, previous_gain = 1, previous_green = 0;
    double transition_green = 0;
    bool seed_pending = false, seed_observed = true, switch_gap_pending = false;
    uint32_t seed_lines = 0, seed_gain = 0, seed_frame_lines = 0;
    uint64_t seed_issued_at = 0;
    unsigned transition_frames = 0;

	camera_worker_thread = true;
	camera_worker_stream = s;
	pthread_setname_np("hakios-camera");
	/* Sensor cold start (open + SENSOR select) runs here, not on the graph
	 * Start thread: the kernel write takes seconds on a cold sensor and
	 * hung outright on 2026-12-17 (stream begin logged, then nothing;
	 * session stuck in Starting Running with 0 frames). Graph Start must
	 * return so CMCapture can finish starting; frames arrive async, and
	 * a start failure faults the stream like any other worker error. */
	if (device < 0) {
		device = open(HAKIOS_CAMERA_DEVICE, O_RDWR | O_CLOEXEC);
		if (device < 0) {
			int open_error = errno;
			stream_fault(s, open_error);
			say("camera controller open denied: sensor=%u errno=%d", s->physical_sensor, open_error);
			s->graph_running = false;
			s->running = false;
			camera_worker_thread = false;
			camera_worker_stream = NULL;
			return NULL;
		}
		s->camera_fd = device;
		ssize_t sent = stream_select_sensor(s, device, s->physical_sensor);
		if (sent != (ssize_t)sizeof(struct hakios_camera_command)) {
			int error = sent < 0 ? errno : EMSGSIZE;
			stream_fault(s, error);
			(void)close_camera_once(s, device);
			say("physical sensor start rejected: first_errno=%d stop_errno=%d close_errno=%d", error,
			    atomic_load(&s->stop_errno), atomic_load(&s->close_errno));
			s->graph_running = false;
			s->running = false;
			camera_worker_thread = false;
			camera_worker_stream = NULL;
			return NULL;
		}
		say("stream: physical frames begin (format %d)", s->format_index);
	}
	isp_init(&isp);
	{
		pthread_t wd;
		uint64_t gen = atomic_fetch_add(&wd_gen, 1) + 1;
		wd_mark("start");
		if (pthread_create(&wd, NULL, wd_thread, (void *)(uintptr_t)gen) == 0) pthread_detach(wd);
	}
	while (s->running) {
		ssize_t n;
		wd_mark("loop");

        struct lens_choice choice=stream_lens(s,atomic_load(&s->zoom));
        if(choice.sensor!=s->physical_sensor) {
            uint64_t now = mach_absolute_time();
            if (candidate_sensor != choice.sensor) {
                candidate_sensor = choice.sensor; candidate_since = now;
            }
            /* Decisive crossings and same-direction sweeps switch at once;
             * anchor jitter keeps the stability/dwell guard (switch27.h).
             * Never claim the new lens is already applied. */
            struct plj110_switch27 policy = {
                .from_base = s->base_zoom, .to_base = choice.base_zoom,
                .zoom = choice.requested_zoom,
                .candidate_ms = elapsed_ms(now, candidate_since),
                .since_switch_ms = switched_at ? elapsed_ms(now, switched_at) : 1e9,
                .last_direction = last_switch_direction,
            };
            bool stable = plj110_switch27_ready(&policy);
            /* This boundary is outside RAW rendering/handlers. Never switch
             * a queued shutter to another lens or join a callback thread. */
            pthread_mutex_lock(&s->lock);
            bool switch_now=stable && s->zoom == choice.requested_zoom &&
                s->running && !s->stopping && !s->lens_switching &&
                !s->stills_wanted && !s->callback_active;
            if(switch_now && s->run_epoch==UINT64_MAX) {pthread_mutex_unlock(&s->lock);error=EOVERFLOW;break;}
            if(switch_now)s->lens_switching=true;
            pthread_mutex_unlock(&s->lock);
            if (switch_now) {
                uint32_t remaining = 0;
                int query = plj110_camera_switch_remaining(&remaining);
                if (query || !remaining) {
                    pthread_mutex_lock(&s->lock);
                    s->lens_switching=false;
                    /* Do not overwrite a newer request made during the query. */
                    if (s->zoom == choice.requested_zoom) s->zoom=s->applied_zoom;
                    pthread_mutex_unlock(&s->lock);
                    say("rear switch refused BEFORE STOP: capacity query=%d remaining=%u; live stream retained",
                        query, remaining);
                    switch_now=false;
                }
            }
            if(switch_now) {
                uint32_t old_sensor=s->physical_sensor;
                switch_candidate_at=candidate_since;
                switch_close_began=mach_absolute_time();
                error=close_camera_once(s,device);device=-1;
                switch_close_ms=elapsed_ms(mach_absolute_time(),switch_close_began);
                if(error || !s->running)break;
                /* The receipt plus descriptor close must succeed BEFORE
                 * opening the next cold sensor. No retry/rollback after fault. */
                uint64_t open_began=mach_absolute_time();
                device=open(HAKIOS_CAMERA_DEVICE,O_RDWR|O_CLOEXEC);
                if(device<0) {error=errno;break;}
                s->camera_fd=device;
                ssize_t sent=stream_select_sensor(s,device,choice.sensor);
                if(sent!=(ssize_t)sizeof(struct hakios_camera_command)) {error=sent<0?errno:EMSGSIZE;break;}
                switch_open_ms=elapsed_ms(mach_absolute_time(),open_began);
                pthread_mutex_lock(&s->lock);
                s->physical_sensor=choice.sensor;s->base_zoom=choice.base_zoom;
                s->applied_zoom=choice.requested_zoom;s->run_epoch++;
                pthread_mutex_unlock(&s->lock);
                /* Keep the RAW allocation: reallocating ~15 MiB per switch
                 * only adds malloc/page-fault latency to the freeze. The
                 * header branch grows it if the new sensor is larger. */
                need_header=true;bytes=0;last_sequence=0;tuned_for=~0u;
                seed_frames=0;
                last_switch_direction=plj110_switch27_direction(policy.from_base,policy.to_base);
                memset(delivery_faults, 0, sizeof(delivery_faults));
                said_rate_wait=false; graph_admission_reported=0;
                /* Keep graph/pools/host timestamps. Reset sensor-specific
                 * LSC/CCM/AF, carry only bounded common WB gains, not calibration. */
                float wb[3]; memcpy(wb, isp.wb, sizeof(wb));
                isp_init(&isp);
                for (unsigned i = 0; i < 3; i++) isp.wb[i] = fmaxf(0.5f, fminf(wb[i], 4));
                memset(&af,0,sizeof(af));lux=cct=-1;
                transition_green=previous_green;transition_frames=8;
                seed_pending=previous_exposure_ns>0;seed_observed=!seed_pending;
                switched_at=mach_absolute_time();old_done=last_time;
                old_delivered_sof=last_delivered_sof;switch_gap_pending=true;
                candidate_sensor=0;
                say("rear lens switched %u -> %u: %.2fx (base %.2fx), physical close/start; no fusion",
                    old_sensor,choice.sensor,choice.requested_zoom,choice.base_zoom);
                continue;
            }
        } else candidate_sensor=0;

		if (need_header) {
			wd_mark("read-header");
#ifdef PLJ110_D93_GRAPH
			error = plj110_camera_first_header_generation(device, s->physical_sensor, &head, &raw_generation);
			if (!s->running) { error = 0; break; }
			if (error) {
				say("first RAW header rejected: sensor=%u errno=%d hdr_sensor=%u fmt=%u bayer=%u %ux%u stride=%u focus=%u seq=%llu",
					s->physical_sensor, error, head.sensor, head.format, head.bayer,
					head.width, head.height, head.stride, head.focus,
					(unsigned long long)head.sequence);
				break;
			}
#else
			n = read(device, &head, sizeof(head));
			int read_error = n < 0 ? errno : 0;

			if (!s->running) { say("worker: stream no longer running after header read n=%zd errno=%d", n, read_error); break; }
			if (n != (ssize_t)sizeof(head)) {
				if (n < 0 && (read_error == EAGAIN || read_error == EINTR)) continue;
				error = n < 0 ? read_error : EMSGSIZE;
				break;
			}
			/* Start already selected this sensor synchronously. A mismatched record is not permission to reissue SENSOR. */
			if (!plj110_camera_valid_frame(&head, s->physical_sensor)) {
                say("invalid RAW10 header: sensor=%u expected=%u format=%u bayer=%u size=%ux%u stride=%u header=%u; stopping",
                    head.sensor, s->physical_sensor, head.format, head.bayer, head.width, head.height,
                    head.stride, head.header_bytes); error=EPROTO; break;
            }
#endif
            bytes = sizeof(head) + (size_t)head.stride * head.height;
            if (bytes > buffer_capacity) {
                free(buffer);
                buffer = malloc(bytes);
                buffer_capacity = buffer ? bytes : 0;
            }
            if (!buffer) { error=ENOMEM; break; }
            need_header = false;
			say("frames of %ux%u from the kernel (the %s)", head.width, head.height, s->camera->name);
			continue;
		}
		wd_mark("read-raw");
		static uint64_t pf_t0, pf_t1, pf_read, pf_proc, pf_dlv, pf_n, pf_last, pf_gap;
		pf_t0 = mach_absolute_time();
		n = read(device, buffer, bytes);
		pf_t1 = mach_absolute_time();
		int read_error = n < 0 ? errno : 0;
		wd_mark("measure");

		if (!s->running) { say("worker: stream no longer running after RAW read n=%zd errno=%d", n, read_error); break; }
		if (n != (ssize_t)bytes) {
			if (n < 0 && (read_error == EAGAIN || read_error == EINTR)) {
#ifdef PLJ110_D93_GRAPH
				error = plj110_camera_live_generation(device, s->physical_sensor, &raw_generation);
				if (error) break;
#endif
				continue;
			}
			error = n < 0 ? read_error : EMSGSIZE;
			break;
		}

		const struct hakios_camera_frame *f = (const void *)buffer;
		if (!plj110_camera_valid_packet(f, &head, s->physical_sensor, bytes,
                last_sequence, last_sof, last_time)) {
            say("invalid/stale frame: sensor=%u expected=%u seq=%llu prior=%llu SOF=%llu prior=%llu "
                "DONE=%llu prior=%llu size=%ux%u stride=%u bytes=%zu; not delivering",
                f->sensor, s->physical_sensor, (unsigned long long)f->sequence, (unsigned long long)last_sequence,
                (unsigned long long)hakios_camera_sof_time(f), (unsigned long long)last_sof,
                (unsigned long long)f->time, (unsigned long long)last_time, f->width, f->height, f->stride, bytes);
            error=EPROTO; break;
        }
        bool first_raw = last_sequence == 0;
        last_sequence=f->sequence;last_time=f->time;last_sof=hakios_camera_sof_time(f);
        const uint8_t *raw = buffer + f->header_bytes;
		struct hakios_camera_command c;

		isp_measure(&isp, f, raw, &st);
		if (first_raw) {
			say("first RAW read: sensor=%u seq=%llu stride=%u bayer=%u SOF=%llu DONE=%llu "
			    "sampled cells=%u mean RGB above black=%.1f/%.1f/%.1f green low bin=%u",
			    f->sensor, f->sequence, f->stride, f->bayer, last_sof, last_time,
			    st.cells, st.mean[0], st.mean[1], st.mean[2], st.hist[0]);
		}
		isp_awb(&isp, &st);
		if (f->sensor != tuned_for) {
			tuned_for = f->sensor;
			load_tuning(&isp, f->sensor);
		}
		/*
		 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
		 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
		 */
		lux = lux < 0 ? lux_index(&isp, f) : lux * 0.9f + lux_index(&isp, f) * 0.1f;
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
		pthread_mutex_lock(&s->lock);
        choice=stream_lens(s,atomic_load(&s->zoom));
        if(choice.sensor==s->physical_sensor)s->applied_zoom=choice.requested_zoom;
        isp.zoom=s->applied_zoom/s->base_zoom;
		bool af_now = s->af_now, af_locked = s->af_locked;
		float af_window[4];
		double maximum = fmin(s->max_fps, s->allowed_fps);
		double minimum = s->recording ? maximum : fmin(s->min_fps, maximum);

		memcpy(af_window, s->af_window, sizeof(af_window));
		s->af_now = false;
		pthread_mutex_unlock(&s->lock);
		isp.turned = s->camera->turned;
		if (!isp_frame_rate(&isp, f, minimum, maximum)) { error = ERANGE; break; }
		if (seed_pending) {
			uint32_t step = isp_exposure_step(f->sensor), low = isp_exposure_minimum(f->sensor);
			double requested = previous_exposure_ns / f->line_ns;
			uint32_t high = (isp.max_frame_lines - f->margin) / step * step;
			seed_lines = (uint32_t)fmin(fmax(requested, low), high) / step * step;
			seed_gain = (uint32_t)fmin(fmax(previous_gain * f->gain_unity, f->gain_unity), f->gain_max);
			seed_frame_lines = seed_lines + f->margin;
			if (seed_frame_lines < isp.min_frame_lines) seed_frame_lines = isp.min_frame_lines;
			seed_frame_lines = (seed_frame_lines + step - 1) / step * step;
			c = (struct hakios_camera_command){.command=HAKIOS_CAMERA_EXPOSURE,
			    .a=seed_lines,.b=seed_gain,.c=seed_frame_lines};
			ssize_t sent = write(device, &c, sizeof(c));
			if (sent != sizeof(c)) { error = sent < 0 ? errno : EMSGSIZE; break; }
			isp.asked_lines=seed_lines;isp.asked_gain=seed_gain;isp.asked_frame_lines=seed_frame_lines;isp.asked=true;
			seed_issued_at=mach_absolute_time();
			seed_pending=false;
			/* Fall through and deliver this real new-lens frame (metadata
			 * carries its true exposure; luminance easing covers the
			 * transition). Discarding it only lengthened the freeze.
			 * The lens is not claimed settled until the seed is observed. */
		}
		if (!seed_observed) {
			seed_frames++;
			seed_observed=f->exposure_lines==seed_lines && f->frame_lines==seed_frame_lines &&
			    abs((int)f->gain-(int)seed_gain) <= (int)(seed_gain/32+2);
			if (!seed_observed &&
			    elapsed_ms(mach_absolute_time(), seed_issued_at) > 2000) {
				error=ETIMEDOUT; say("rear seed controls not observed; no retry/replay"); break;
			}
			/* Deliver while waiting for the seed to land; AE stays off
			 * below so it cannot fight the seed write. */
		}
		if (seed_observed && isp_ae(&isp, f, &st, &c)) {
			wd_mark("ae-write");
			ssize_t sent = write(device, &c, sizeof(c));
			wd_mark("after-ae");

			if (sent != sizeof(c)) {
                error = sent < 0 ? errno : EMSGSIZE;
                isp.asked = false; say("AE rejected: %s", strerror(error));
                break;
            }
		}
		/* This RAW may precede a rate-control update. Do not publish it
		 * under the new video rate contract until actual frame length agrees. */
		if (f->frame_lines < isp.min_frame_lines || f->frame_lines > isp.max_frame_lines) {
            if (!said_rate_wait) {
                said_rate_wait=true;
                say("frame rate admission waiting: sensor=%u seq=%llu lines=%u expected=%u..%u fps=%.2f..%.2f",
                    f->sensor, (unsigned long long)f->sequence, f->frame_lines,
                    isp.min_frame_lines, isp.max_frame_lines, minimum, maximum);
            }
            continue;
        }
		if (af_now) {
			/* (whatever it was doing: at once, from the next frame) */
			af.state = AF_STEADY;
			af.now = true;
			af.sweep = true;
		}
		wd_mark("af");
		af_frame(device, &af, f, raw, af_window, af_locked);
		wd_mark("after-af");
		s->frames++;

		/* Luminance easing uses ONLY new-lens RAW and its measured levels.
		 * No image replay/crossfade or fake time. Not parallax/optical calibration. */
		struct isp presentation = isp;
		if (transition_frames && transition_green > 1 && st.mean[1] * isp.digital > 1) {
			double ratio = fmax(0.5, fmin(2, transition_green / (st.mean[1] * isp.digital)));
			double ease = pow(ratio, (double)transition_frames / 8);
			if (st.bright * isp.digital * ease > 0.95 * 959 && ease > 1)
				ease = fmax(1, 0.95 * 959 / (st.bright * isp.digital));
			presentation.digital = (float)fmin(4, isp.digital * ease);
		}
		previous_exposure_ns=(double)f->exposure_lines*f->line_ns;
		previous_gain=(double)f->gain/f->gain_unity;
		previous_green=st.mean[1]*presentation.digital;
		/* Idle/disabled outputs do not consume a per-frame metadata dictionary.
		 * One immutable source is sufficient for all admitted consumers. */
		CFDictionaryRef metadata = NULL;
		bool invoked = false;

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and mediaserverd dies of SIGSEGV. The frames
		 * before that are read and thrown away, which is also what settles the exposure.
		 */
        /* Capture at most one snapshot per graph state. The graph may start
         * after RAW begins, so keep both pre-start and started evidence. */
        if(!(graph_admission_reported & (s->graph_running ? 2u : 1u))) {
            pthread_mutex_lock(&s->lock);
            bool graph=s->graph_running, running=s->running;
            unsigned configured=0, handlers=0, enabled=0, known=0;
            for (unsigned i=0;i<OUTPUTS;i++) {
                if(s->out[i].config)configured|=1u<<i;
                if(s->out[i].handler)handlers|=1u<<i;
                if(s->out[i].enabled)enabled|=1u<<i;
                if(s->out[i].enabled_known)known|=1u<<i;
            }
            pthread_mutex_unlock(&s->lock);
            unsigned state_bit=graph?2u:1u;
            if(!(graph_admission_reported&state_bit)) {
                graph_admission_reported|=state_bit;
                say("RAW graph admission: sensor=%u seq=%llu running=%u graph=%u config_mask=%x handler_mask=%x enabled_mask=%x known_mask=%x (slots PrimaryScaler/SecondaryScaler/StillImage)",
                    f->sensor,(unsigned long long)f->sequence,running,graph,configured,handlers,enabled,known);
            }
        }
		uint64_t pf_t2 = mach_absolute_time();
		for (unsigned i = 0; s->graph_running && i < OUTPUTS; i++) {
			struct output_snapshot snapshot = { 0 };

			if (!snapshot_take(s, i, hakios_camera_sof_time(f), &snapshot)) continue;
			if (!metadata) metadata = frame_metadata(&presentation, f, &st, s->port, s->applied_zoom,
			    (af.state == AF_CLIMB || af.state == AF_SWEEP || af.state == AF_FINE_SEARCH) ? 2 : 0,
			    af_locked);
			invoked |= deliver(s, &snapshot, &presentation, f, raw, metadata, &delivery_faults[i]);
			snapshot_release(&snapshot);
		}
		{ /* diag46: where a frame's time goes in the bridge, every 32 frames */
			uint64_t pf_t3 = mach_absolute_time();
			pf_read += pf_t1 - pf_t0; pf_proc += pf_t2 - pf_t1; pf_dlv += pf_t3 - pf_t2;
			if (pf_last) pf_gap += pf_t3 - pf_last;
			pf_last = pf_t3;
			if (++pf_n == 32) {
				say("perf: frames=32 interval_ms=%.1f read_ms=%.1f process_ms=%.1f deliver_ms=%.1f",
				    elapsed_ms(pf_gap, 0) / 31, elapsed_ms(pf_read, 0) / 32, elapsed_ms(pf_proc, 0) / 32,
				    elapsed_ms(pf_dlv, 0) / 32);
				pf_n = pf_read = pf_proc = pf_dlv = pf_gap = 0;
			}
		}
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		if (invoked) {
			last_delivered_sof = hakios_camera_sof_time(f);
			if (switch_gap_pending) {
				say("rear switch first real handler: sensor=%u source_gap=%.1f ms (handler SOF observations) "
				    "done_gap=%.1f ms start_to_RAW=%.1f ms (DONE observations); same graph/host clock",
				    f->sensor, old_delivered_sof ? elapsed_ms(last_delivered_sof, old_delivered_sof) : 0,
				    old_done ? elapsed_ms(f->time, old_done) : 0, elapsed_ms(f->time, switched_at));
				/* Freeze attribution: decision wait + serial close + open/select
				 * + seed frames, candidate request to first delivered handler. */
				say("rear switch timeline: sensor=%u decision_ms=%.1f close_ms=%.1f open_select_ms=%.1f "
				    "seed_frames=%u candidate_to_handler_ms=%.1f",
				    f->sensor,
				    switch_candidate_at ? elapsed_ms(switch_close_began, switch_candidate_at) : 0,
				    switch_close_ms, switch_open_ms, seed_frames,
				    switch_candidate_at ? elapsed_ms(mach_absolute_time(), switch_candidate_at) : 0);
				switch_gap_pending=false;
			}
		}
		if (transition_frames && --transition_frames == 0) {
			pthread_mutex_lock(&s->lock);
			s->lens_switching=false;
			pthread_mutex_unlock(&s->lock);
		}
		if (s->frames == 1 || s->frames % 300 == 0) {
			say("frame %llu: exposure %.1f ms, gain %.1fx, digital %.2fx, green %.0f above black; white balance R %.2f "
			    "B %.2f, lux index %.0f, about %.0f K", f->sequence, f->exposure_lines * (double)f->line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.digital, st.mean[1], isp.wb[0], isp.wb[2], lux, cct);
		}
	}
	stream_fault(s, error);
	s->graph_running = false;
	free(buffer);
	wd_mark("worker-close");
    if(device>=0)(void)close_camera_once(s, device);
	s->running = false;
	atomic_fetch_add(&wd_gen, 1); /* diag29: end the stage watchdog */
	say("frames stopped (%llu): first_errno=%d stop_errno=%d close_errno=%d", (unsigned long long)s->frames,
	    atomic_load(&s->first_errno), atomic_load(&s->stop_errno), atomic_load(&s->close_errno));
	camera_worker_thread = false;
	camera_worker_stream = NULL;
	return NULL;
}

/* Reservation is bookkeeping. Only graph Start owns a worker and a sensor. */
static int capture_join_errno; /* protected by capture_control; a failed join is never blindly retried */

static OSStatus
stream_stop_locked(CMBaseObjectRef o, CMBaseObjectRef *release, const char *reason)
{
	struct stream *s = stream_of(o);

	if (capture_join_errno) return ERR_NOT_AVAILABLE;
	say("stream stop requested: reason=%s self=%p camera=%u physical_sensor=%u worker_started=%d frames=%llu running=%d graph=%d",
	    reason, (void *)o, s->camera->sensor, s->physical_sensor, s->worker_started,
	    (unsigned long long)s->frames, s->running, s->graph_running);
	pthread_mutex_lock(&s->lock);
	s->stopping = true;
	s->running = false;
	s->shadow = false;
	s->graph_running = false; /* close admission before waiting for any render/callback */
	bool in_callback = s->callback_active;
	pthread_mutex_unlock(&s->lock);
	if (in_callback) {
		/* A handler can depend synchronously on this caller, even on another thread. No join cycle.
		 * Worker finishes the admitted callback and closes once; the active pin remains until a real join. */
		return ERR_NOT_AVAILABLE;
	}
	/* No worker-required lock held across join. The active reference pins this storage/context. */
	if (s->worker_started) {
		if (active_stream != o) {
			capture_join_errno = EPROTO;
			stream_fault(s, EPROTO);
			return ERR_NOT_AVAILABLE;
		}
		int error = pthread_join(s->worker, NULL);

		if (error) {
			capture_join_errno = error;
			stream_fault(s, error);
			say("stream join failed errno=%d; active context retained, no retry", error);
			return ERR_NOT_AVAILABLE;
		}
		s->worker_started = false;
	}
	if (active_stream == o) {
		*release = active_stream;
		active_stream = NULL;
	}
	CVPixelBufferRef held[OUTPUTS][HELD];

	pthread_mutex_lock(&s->lock);
	for (unsigned i = 0; i < OUTPUTS; i++) detach_held(&s->out[i], held[i]);
	pthread_mutex_unlock(&s->lock);
	for (unsigned i = 0; i < OUTPUTS; i++)
		for (unsigned h = 0; h < HELD; h++) if (held[i][h] != NULL) CVPixelBufferRelease(held[i][h]);
	/* A prewarm-only failure is speculative: worker joined above, so
	 * clear latched errnos and allow a later real graph start to retry
	 * instead of pinning this stream object forever. */
	if (s->prewarm_only && !s->graph_running) {
		atomic_store(&s->first_errno, 0);
		atomic_store(&s->stop_errno, 0);
		atomic_store(&s->close_errno, 0);
		s->prewarm_only = false;
	}
	int error = atomic_load(&s->first_errno), stop_error = atomic_load(&s->stop_errno),
	    close_error = atomic_load(&s->close_errno);

	if (!error && !stop_error && !close_error && !atomic_load(&capture_retire_errno)) {
		pthread_mutex_lock(&s->lock);
		unsigned cancelled = s->stills_wanted;
		struct still_request *cancelled_requests = s->stills_head;

		s->stills_wanted = 0; /* Explicit stop cancels old requests; never count them as pictures given. */
		s->stills_consumed = s->stills_issued;
		s->stills_head = s->stills_tail = NULL;
		s->recording = false;
		pthread_mutex_unlock(&s->lock);
		stills_release(cancelled_requests);
		say("stream stopped: frames=%llu photographs=%llu cancelled=%u", (unsigned long long)s->frames,
		    (unsigned long long)s->stills_given, cancelled);
		return 0;
	}
	say("stream stop rejected: first_errno=%d stop_errno=%d close_errno=%d shared_retire_errno=%d", error,
	    stop_error, close_error,
	    atomic_load(&capture_retire_errno));
	return ERR_NOT_AVAILABLE;
}

static OSStatus
stream_begin_prewarm(CMBaseObjectRef o, bool graph, bool prewarm)
{
	struct stream *s = stream_of(o);
	CMBaseObjectRef release = NULL;
	OSStatus result = ERR_NOT_AVAILABLE;

	say("stream begin requested: graph=%u self=%p camera=%u physical_sensor=%u ready_mask=%x running=%u worker_started=%u",
	    graph, (void *)o, s->camera->sensor, s->physical_sensor, s->ready_mask, s->running, s->worker_started);
	if (camera_worker_thread || pthread_mutex_trylock(&capture_control) != 0) return ERR_NOT_AVAILABLE;
	if (capture_join_errno || atomic_load(&capture_retire_errno) || atomic_load(&s->first_errno)) goto done;
	pthread_mutex_lock(&s->lock);
	bool epoch_exhausted = !s->running && s->run_epoch == UINT64_MAX;

	pthread_mutex_unlock(&s->lock);
	if (epoch_exhausted) goto done;
	if (s->shadow && (active_stream == NULL || active_stream == o)) {
		/* The live stream is gone (a real flip stops it first): start this one for real. */
		pthread_mutex_lock(&s->lock);
		s->shadow = false;
		s->running = false;
		s->graph_running = false;
		pthread_mutex_unlock(&s->lock);
		say("stream shadow promoted to a real start: camera=%u", s->camera->sensor);
	}
	/* Reap even a worker that already exited: running=false is not retirement or permission to open another sensor. */
	if (active_stream != NULL && active_stream != o) {
		struct stream *active = stream_of(active_stream);
		say("stream replace requested: next_camera=%u next_physical_sensor=%u active_camera=%u active_physical_sensor=%u active_running=%u",
		    s->camera->sensor, s->physical_sensor, active->camera->sensor, active->physical_sensor, active->running);
		/* The device advertises wide+front as two streams, so mediaserverd
		 * starts stream 2 right after stream 1's first frame (logs 407-421).
		 * Replacing a live stream forced the SMMU retire every time and the
		 * phone reset in it. A real flip stops the active stream first, so only
		 * refuse a concurrent start and keep the live sensor streaming. */
		if (active->running && active->worker_started && active->prewarm_only && !active->graph_running) {
			/* A prewarm-only sensor yields to a real start of another stream
			 * (e.g. Camera opens on the front lens): retire it, then proceed. */
			say("stream prewarm preempted by camera=%u", s->camera->sensor);
			result = stream_stop_locked(active_stream, &release, "stream-begin:preempt-prewarm");
			if (result) goto done;
		} else if (active->running && active->worker_started) {
#ifdef PLJ110_D93_GRAPH
			/* No concurrent sensor and no success for a stream with zero
			 * frames. Wait for a real Stop/retirement before flipping. */
			say("concurrent graph rejected: camera=%u active=%u", s->camera->sensor, active->camera->sensor);
			result = ERR_NOT_AVAILABLE;
			goto done;
#else
			/* Refusing made mediaserverd relinquish the whole device (diag9/10).
			 * Report this stream started as a shadow: no sensor, no frames. */
			pthread_mutex_lock(&s->lock);
			bool was_shadow = s->shadow;
			s->shadow = true;
			s->stopping = false;
			s->running = true;
			if (graph) s->graph_running = true;
			pthread_mutex_unlock(&s->lock);
			say("stream shadow %s: camera=%u graph=%u while camera=%u streams (no hardware, no frames)",
			    was_shadow ? "update" : "start", s->camera->sensor, graph, active->camera->sensor);
			result = 0;
			goto done;
#endif
		}
		result = stream_stop_locked(active_stream, &release, "stream-begin:replace-active");
		if (result) goto done;
	}
	if (s->running) {
		if (active_stream != o || !s->worker_started) { result = ERR_NOT_AVAILABLE; goto done; }
		if (graph) s->prewarm_only = false;
		if (graph) {
			pthread_mutex_lock(&s->lock);
			s->graph_running = true;
			pthread_mutex_unlock(&s->lock);
			say("stream graph start: running=%d worker_started=%d graph=1", s->running, s->worker_started);
		}
		result = 0;
		goto done;
	}
	if (s->worker_started) {
		result = stream_stop_locked(o, &release, "stream-begin:reap-exited");
		if (result) goto done;
	}
    struct lens_choice choice=stream_lens(s,atomic_load(&s->zoom));
	/* Open + sensor select happen in worker() (see there): doing the
	 * cold-start write here blocked graph Start for seconds, and hung
	 * it entirely when the kernel start stalled. */
	s->camera_fd = -1;
	s->frames = 0;
	pthread_mutex_lock(&s->lock);
	s->run_epoch++;

    s->physical_sensor=choice.sensor;s->applied_zoom=choice.requested_zoom;s->base_zoom=choice.base_zoom;
    s->lens_switching=false;
	s->stopping = false;
	s->graph_running = graph;
	s->running = true;
	pthread_mutex_unlock(&s->lock);
	active_stream = (CMBaseObjectRef)CFRetain(o);
	int error = pthread_create(&s->worker, NULL, worker, o);

	if (error) {
		s->running = false;
		s->graph_running = false;
		stream_fault(s, error);
		/* release can already be the previous sensor; do not release either under this mutex. */
		CMBaseObjectRef failed = active_stream;

		active_stream = NULL;
		pthread_mutex_unlock(&capture_control);
		if (release != NULL) CFRelease(release);
		CFRelease(failed);
		return ERR_NOT_AVAILABLE;
	}
	s->worker_started = true;
	s->prewarm_only = prewarm;
	result = 0;
	say("stream: worker started, sensor start async (format %d, graph=%u)", s->format_index, graph);
done:
	pthread_mutex_unlock(&capture_control);
	if (release != NULL) CFRelease(release);
	return result;
}

static OSStatus stream_stop_reason(CMBaseObjectRef o, const char *reason);

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	return stream_begin_prewarm(o, graph, false);
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	return stream_begin(o, true);
}

/* Sensor prewarm: cameracaptured creates the device (prewarmDefaultVideoDevice)
 * seconds before the graph starts, while the kernel SENSOR select takes
 * ~2.4 s cold on the back lens. Starting the back stream then (graph=false:
 * frames read and discarded, exposure settles) overlaps that cold start with
 * app launch and graph build, so graph Start only flips graph_running and the
 * first preview frame is already flowing. Bounded: a prewarm nobody adopts
 * is stopped after 8 s, and a real start of another stream preempts it. */
static void *
prewarm_timeout(void *context)
{
	CMBaseObjectRef o = context;
	struct timespec ts = { .tv_sec = 8, .tv_nsec = 0 };
	nanosleep(&ts, NULL);
	for (int attempt = 0; attempt < 50 && pthread_mutex_trylock(&capture_control) != 0; attempt++) {
		struct timespec retry = { .tv_sec = 0, .tv_nsec = 100000000 };
		nanosleep(&retry, NULL);
		if (attempt == 49) { CFRelease(o); return NULL; }
	}
	{
		struct stream *s = stream_of(o);
		bool stale = active_stream == o && s->prewarm_only && !s->graph_running;
		pthread_mutex_unlock(&capture_control);
		if (stale) {
			say("stream prewarm timeout: stopping unadopted sensor");
			(void)stream_stop_reason(o, "prewarm-timeout");
		}
	}
	CFRelease(o);
	return NULL;
}

static void __attribute__((unused))
prewarm_back_stream(CMBaseObjectRef back)
{
	if (stream_begin_prewarm(back, false, true) != 0) return;
	say("stream prewarm: back sensor starting ahead of graph");
	pthread_t timer;
	if (pthread_create(&timer, NULL, prewarm_timeout, (void *)CFRetain(back)) == 0)
		pthread_detach(timer);
	else
		CFRelease(back);
}

static OSStatus
stream_stop_reason(CMBaseObjectRef o, const char *reason)
{
	CMBaseObjectRef release = NULL;

	if (camera_worker_thread) {
		struct stream *s = stream_of(o);

		if (s == camera_worker_stream) {
			pthread_mutex_lock(&s->lock);
			s->stopping = true;
			s->graph_running = false;
			s->running = false;
			pthread_mutex_unlock(&s->lock);
			say("stream stop requested from worker: reason=%s", reason);
		}
		return ERR_NOT_AVAILABLE; /* close requested, but this thread cannot join itself or attest retirement */
	}
	if (pthread_mutex_trylock(&capture_control) != 0) return ERR_NOT_AVAILABLE;
	OSStatus result = stream_stop_locked(o, &release, reason);

	pthread_mutex_unlock(&capture_control);
	if (release != NULL) CFRelease(release);
	return result;
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	return stream_stop_reason(o, "stream-stop:vtable");
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (deliver()) only. Never attach another frame's latest metadata. Graph-added keys
 * remain, but a contradictory port or source PTS is an error, not a reason to combine two frames.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	static _Atomic bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;
	CMTime pts;

	if (!atomic_exchange(&said, true)) {
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return ERR_PARAM;
	}
	if (!metadata_time(ours, s->port, &pts)) return ERR_NOT_AVAILABLE;
	CFRetain(ours);
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		CFTypeRef port = CFDictionaryGetValue(theirs, md_key[MD_PORT]);
		CFTypeRef stamp = CFDictionaryGetValue(theirs, md_key[MD_PTS]);

		if ((port != NULL && !CFEqual(port, s->port)) || (stamp != NULL &&
		    (CFGetTypeID(stamp) != CFDictionaryGetTypeID() || !CMTIME_IS_NUMERIC(CMTimeMakeFromDictionary(stamp)) ||
		    CMTimeCompare(CMTimeMakeFromDictionary(stamp), pts) != 0))) {
			CFRelease(ours);
			return ERR_PARAM;
		}
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		if (m == NULL) {
			CFRelease(ours);
			return ERR_NOT_AVAILABLE;
		}
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else if (theirs != NULL) {
		CFRelease(ours);
		return ERR_PARAM;
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	bool attached = CMGetAttachment(sbuf, md_attachment, NULL) == m;

	CFRelease(m);
	CFRelease(ours);
	return attached ? 0 : ERR_NOT_AVAILABLE;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
#ifdef PLJ110_D93_GRAPH
	struct stream *s = stream_of(o);
	pthread_mutex_lock(&s->lock);
	(void)torch_close_locked(s);
	pthread_mutex_unlock(&s->lock);
#endif
	return stream_stop_reason(o, "stream-invalidate");
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	if (stream_stop_reason(o, "stream-finalize")) say("stream finalize: stop status was not successful");
	stills_release(s->stills_head); /* unfulfilled requests are discarded, never counted as photographs */
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			Block_release(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
#ifndef PLJ110_D93_GRAPH
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
#endif
#ifdef PLJ110_D93_GRAPH
	pthread_mutex_lock(&s->lock);
	(void)torch_close_locked(s);
	pthread_mutex_unlock(&s->lock);
#else
	if (s->torch >= 0) {
		close(s->torch);
	}
#endif
}

#ifndef PLJ110_ENTRY27
static CFStringRef
stream_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<PLJ110CaptureStream: physical camera>"));
}
#endif

#ifdef PLJ110_ENTRY27
static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, NULL, stream_copy_property, stream_set_property,
	NULL, NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments, NULL, NULL };
_Static_assert(sizeof(struct base_class) == 0x60, "24A446 base ABI");
_Static_assert(sizeof(struct device_class) == 0x40, "24A446 device ABI");
_Static_assert(sizeof(struct stream_class) == 0x30, "24A446 stream ABI");
_Static_assert(sizeof(struct device_vtable) == 0x18, "24A446 device vtable ABI");
_Static_assert(sizeof(struct stream_vtable) == 0x18, "24A446 stream vtable ABI");
static const struct stream_vtable stream_vtable = { NULL, &stream_base, &stream_derived };
#else
static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments };
_Static_assert(sizeof(struct base_class)==88, "20H392 base ABI");
_Static_assert(sizeof(struct device_class)==40, "20H392 device ABI");
_Static_assert(sizeof(struct stream_class)==32, "20H392 stream ABI");
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };
#endif

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	atomic_init(&s->running, false);
	atomic_init(&s->graph_running, false);
	atomic_init(&s->frames, 0);
	atomic_init(&s->stills_given, 0);
	atomic_init(&s->first_errno, 0);
	atomic_init(&s->stop_errno, 0);
	atomic_init(&s->close_errno, 0);
	atomic_init(&s->format_index, 0);
	atomic_init(&s->min_fps, PLJ110_CAMERA_MIN_FRAME_RATE);
	atomic_init(&s->max_fps, 30);
	atomic_init(&s->allowed_fps, PLJ110_CAMERA_MAX_FRAME_RATE_HS); /* effective = min(max_fps, allowed) */
	atomic_init(&s->recording, false);
	atomic_init(&s->zoom, 1);
	pthread_mutex_init(&s->lock, NULL);
#ifdef PLJ110_D93_GRAPH
	s->torch_writer = (struct PLJ110Torch27){ .fd = -1 };
#else
	s->torch = -1;
#endif
    s->camera_fd = -1;
	s->min_fps = PLJ110_CAMERA_MIN_FRAME_RATE;
	s->zoom = 1;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	s->camera = camera;
    s->physical_sensor=camera->sensor;s->applied_zoom=s->base_zoom=1;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
		s->out[i].revision = 1;
	}

#ifdef PLJ110_D93_GRAPH
	s->out[2].bt709 = true; /* ordinary still output, not the recording/preview default */
	/* Keep only D93 match rows within the MT6993 30 Hz ceiling. The
	 * descriptor sizes identify graph presets, not Bayer readout sizes. */
	static const struct format27_spec back_specs[] = {
		{ 4224, 3024, 0, 0, 2464, 1764, 4224, 2640, 2464, 1540, 2464, 1540, 30, false, true, 2 },
		{ 4224, 2640, 0, 0, 0, 0, 4224, 2640, 0, 0, 4224, 2640, 30, false, true, 2 },
	};
	static const struct format27_spec front_specs[] = {
		{ 4032, 3024, 0, 0, 0, 0, 4032, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4032, 3024, 0, 0, 0, 0, 4032, 3024, 0, 0, 4032, 3024, 30, false, true, 2 },
		{ 4032, 2268, 0, 0, 0, 0, 4032, 2268, 0, 0, 4032, 2268, 30, false, true, 2 },
	};
	/* D421 distinguishes a main format from its FES companion by the
	 * absence of the scaler dimensions. Do not fold the two into one row.
	 * Back Photo_NoVerticalOverScan can use the existing 30 Hz path;
	 * Back Photo (4224x3168 non-FES at 60 Hz) cannot. Its 30 Hz companion
	 * is not evidence of 60 Hz physical capture. */
	static const struct format27_spec d421_back_specs[] = {
		{ 4224, 3024, 4032, 3024, 0, 0, 4224, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4224, 3024, 4032, 3024, 2464, 1764, 4224, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4224, 3168, 4032, 3024, 2304, 1728, 4224, 3168, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4224, 3168, 0, 0, 0, 0, 4224, 2376, 0, 0, 4224, 2376, 30, false, true, 0 },
		/* Video-FullSensor-FES-30: crop the 4:3 scaler to 16:9. */
		{ 4224, 3168, 0, 0, 2304, 1728, 4224, 2376, 2304, 1296, 2304, 1296, 30, false, true, 0 },
		/* Photo main row geometry (4224x3168, HQ 4032x3024, no FES; the
		 * 2304x1728 FES companion is the row above). D421 marks it
		 * MaxFrameRate 60, but the physical readout is 30 and both the
		 * preset and 12MP device format cap at 30, so report the real
		 * 30: if the resolver matches on geometry this unlocks
		 * 12MP/Iris (Live Photo) and pano honestly; if fps is an exact
		 * key it stays unresolved until the hs_video mode lands. */
		{ 4224, 3168, 4032, 3024, 0, 0, 4224, 3168, 0, 0, 4032, 3024, 30, false, true, 0 },
		/* Video-60 geometry at the real 30 (UHD30 rides this format with
		 * MaxFrameRateOverride=30). */
		{ 4224, 2384, 0, 0, 0, 0, 4224, 2376, 0, 0, 4224, 2376, 30, false, true, 0 },
		/* Video-60 at its real 60: backed by the kernel's VIDEO60 mode
		 * (vendor hs_video, 4096x2304 RAW10, 3772-line frames); output is
		 * capped to that readout below. Last row: indices above unchanged. */
		{ 4224, 2384, 0, 0, 0, 0, 4224, 2376, 0, 0, 4224, 2376, 60, false, true, 0 },
		/* Video-FES-60: same VIDEO60 readout, FES scaler descriptor.
		 * D421 derives 1080p60/720p60/540p60 from this row; without it
		 * CMCapture drops those device formats at enumeration (r2200). */
		{ 4224, 2384, 0, 0, 2304, 1296, 4224, 2376, 0, 0, 2304, 1296, 60, false, true, 0 },
	};
	static const struct format27_spec d421_tele_specs[] = {
		{ 4224, 3024, 4032, 3024, 2464, 1764, 4224, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4224, 3168, 4032, 3024, 2304, 1728, 4224, 3168, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4224, 3024, 0, 0, 0, 0, 4224, 2376, 0, 0, 4224, 2376, 30, false, true, 0 },
		/* Tele Photo per D421 tele override: 4224x3024@30, FES
		 * companion 2304x1648 (not the back camera geometry above). */
		{ 4224, 3024, 4032, 3024, 0, 0, 4224, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4224, 3024, 4032, 3024, 2304, 1648, 4224, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
	};
	static const struct format27_spec d421_front_specs[] = {
		/* Profile coordinates only. format27 caps output at the actual
		 * 3264x2448 front readout; never upscale to the donor's 12 MP. */
		{ 4032, 3024, 4032, 3024, 0, 0, 4032, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4032, 3024, 4032, 3024, 2112, 1584, 4032, 3024, 0, 0, 4032, 3024, 30, false, true, 0 },
		{ 4032, 3024, 0, 0, 0, 0, 4032, 3024, 0, 0, 3264, 2448, 30, false, false, 0 },
		/* Photo-3088x2316 and its single-frame companion. */
		{ 4032, 3024, 0, 0, 0, 0, 3088, 2316, 0, 0, 3088, 2316, 30, false, true, 0 },
		{ 4032, 3024, 0, 0, 0, 0, 3088, 2316, 0, 0, 3088, 2316, 30, false, false, 0 },
		{ 4032, 3024, 0, 0, 0, 0, 4032, 2268, 0, 0, 4032, 2268, 30, false, true, 0 },
		{ 4032, 3024, 0, 0, 2112, 1584, 4032, 2268, 2112, 1188, 2112, 1188, 30, false, true, 0 },
	};
	bool is_front = CFEqual(port, CFSTR("PortTypeFront"));
	bool is_tele = CFEqual(port, CFSTR("PortTypeBackTelephoto"));
	bool is_uw = CFEqual(port, CFSTR("PortTypeBackSuperWide"));
	const struct format27_spec *specs;
	size_t spec_count;
	if (cmcapture_uses_d421()) {
		if (is_front) {
			specs = d421_front_specs;
			spec_count = sizeof(d421_front_specs) / sizeof(d421_front_specs[0]);
		} else if (is_tele || is_uw) {
			specs = d421_tele_specs;
			spec_count = sizeof(d421_tele_specs) / sizeof(d421_tele_specs[0]);
		} else {
			specs = d421_back_specs;
			spec_count = sizeof(d421_back_specs) / sizeof(d421_back_specs[0]);
		}
	} else {
		specs = is_front ? front_specs : back_specs;
		spec_count = is_front ? (sizeof(front_specs) / sizeof(front_specs[0])) :
		    (sizeof(back_specs) / sizeof(back_specs[0]));
	}
	CFMutableArrayRef format_array = CFArrayCreateMutable(NULL, (CFIndex)spec_count, &kCFTypeArrayCallBacks);
	if (!format_array) { CFRelease(o); return NULL; }
	for (size_t idx = 0; idx < spec_count; idx++) {
		bool hs = specs[idx].max_fps > PLJ110_CAMERA_MAX_FRAME_RATE;
		CFDictionaryRef entry = format27(&specs[idx], camera->fov,
		    camera->formats[1][0], hs ? 2304 : camera->formats[1][1]);
		if (!entry) { CFRelease(format_array); CFRelease(o); return NULL; }
		CFArrayAppendValue(format_array, entry);
		CFRelease(entry);
	}
	s->formats = format_array;
	bool has_torch = false;
	if (CFEqual(port, port_back)) {
		struct plj110_torch_status torch_status;
		has_torch = plj110_torch_status_read(NULL, &torch_status) == 0 &&
		    torch_status.mode == 3 && (torch_status.flags & PLJ110_TORCH_READY) != 0;
	}
	s->supported = supported_stream(has_torch);
#else
	CFDictionaryRef f[2] = { format(camera->formats[0][0], camera->formats[0][1], camera->formats[0][2], false, camera->fov),
		format(camera->formats[1][0], camera->formats[1][1], camera->formats[1][2], false, camera->fov) };

	s->formats = CFArrayCreate(NULL, (const void **)f, plj110_camera_video_profile_ready() ? 2 : 1,
	    &kCFTypeArrayCallBacks); /* video requires qualified software HEVC registration */
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	CFRelease(f[0]);
	CFRelease(f[1]);
#endif
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

#ifdef PLJ110_ENTRY27
/* 24A446 looks up a Fig synchronization group even for a one-camera movie
 * graph. Each group describes exactly one actual stream. Starting and
 * stopping still go through that stream's existing exclusive lifecycle. */
struct sync_group {
	CFArrayRef streams;
	CFDictionaryRef supported;
	_Atomic bool active;
};

static const struct prop sync_group_props[] = {
	{ "SupportedStreams", "Collection", "ReadOnly" },
	{ "ActiveStreams", "Collection", "ReadWrite" },
	{ "SynchronizationPrimaryStream", "Stream", "ReadOnly" },
};

static OSStatus
sync_group_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct sync_group *g = derived_storage(o);
	CFTypeRef value;
	if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(g->supported);
	} else if (key_is(key, "SupportedStreams")) {
		value = CFRetain(g->streams);
	} else if (key_is(key, "ActiveStreams")) {
		value = atomic_load(&g->active) ? CFRetain(g->streams)
		    : CFArrayCreate(allocator, NULL, 0, &kCFTypeArrayCallBacks);
	} else if (key_is(key, "SynchronizationPrimaryStream")) {
		value = CFRetain(CFArrayGetValueAtIndex(g->streams, 0));
	} else {
		say_once("sync group: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return value ? 0 : ERR_NOT_AVAILABLE;
}

static OSStatus
sync_group_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct sync_group *g = derived_storage(o);
	if (!key_is(key, "ActiveStreams")) {
		say_once("sync group: set (not used)", key, value);
		return ERR_UNSUPPORTED;
	}
	if (!value || CFGetTypeID(value) != CFArrayGetTypeID()) return ERR_PARAM;
	CFIndex count = CFArrayGetCount(value);
	if (count && (count != 1 || CFArrayGetValueAtIndex(value, 0) != CFArrayGetValueAtIndex(g->streams, 0)))
		return ERR_PARAM;
	atomic_store(&g->active, count == 1);
	return 0;
}

static void
sync_group_finalize(CMBaseObjectRef o)
{
	struct sync_group *g = derived_storage(o);
	if (g->streams) CFRelease(g->streams);
	if (g->supported) CFRelease(g->supported);
}

static const struct base_class sync_group_base = {
	1, sizeof(struct sync_group), NULL, NULL, sync_group_finalize, NULL,
	sync_group_copy_property, sync_group_set_property, NULL, NULL, NULL, NULL
};
static const struct sync_group_class sync_group_derived = { 1 };
static const struct sync_group_vtable sync_group_vtable = { NULL, &sync_group_base, &sync_group_derived };

static CFArrayRef
sync_groups_create(CFAllocatorRef allocator, CFArrayRef streams)
{
	if (!sync_group_class_id) return NULL;
	CFMutableArrayRef groups = CFArrayCreateMutable(allocator, 0, &kCFTypeArrayCallBacks);
	if (!groups) return NULL;
	for (CFIndex i = 0; i < CFArrayGetCount(streams); i++) {
		CMBaseObjectRef obj = NULL;
		if (derived_create(allocator, &sync_group_vtable, sync_group_class_id(), &obj) || !obj) break;
		struct sync_group *g = derived_storage(obj);
		const void *member = CFArrayGetValueAtIndex(streams, i);
		g->streams = CFArrayCreate(allocator, &member, 1, &kCFTypeArrayCallBacks);
		g->supported = supported(sync_group_props, sizeof(sync_group_props) / sizeof(sync_group_props[0]));
		atomic_init(&g->active, false);
		bool complete = g->streams && g->supported;
		if (complete) CFArrayAppendValue(groups, obj);
		CFRelease(obj);
		if (!complete) break;
	}
	if (CFArrayGetCount(groups) == CFArrayGetCount(streams)) return groups;
	CFRelease(groups);
	return NULL;
}
#endif

struct device {
	CFArrayRef      streams;
	CFDictionaryRef supported;
#ifdef PLJ110_ENTRY27
	CFArrayRef      sync_groups;
#endif
};

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
#ifdef PLJ110_ENTRY27
		if (!d->sync_groups) return ERR_NOT_AVAILABLE;
		value = CFRetain(d->sync_groups);
#else
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
#endif
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
    struct device *owner=derived_storage(o);
    if(streams && CFGetTypeID(streams)!=CFArrayGetTypeID())return ERR_PARAM;
    if(streams && CFArrayGetCount(streams)>1)return ERR_UNSUPPORTED; /* no concurrent/fusion grant */
    if(streams && CFArrayGetCount(streams)==1 &&
       !CFArrayContainsValue(owner->streams,CFRangeMake(0,CFArrayGetCount(owner->streams)),
           CFArrayGetValueAtIndex(streams,0)))return ERR_PARAM;
	if (requests++ < 3) {
		say("device: streams asked for (%ld) request=%u%s", streams ? (long)CFArrayGetCount(streams) : 0L,
		    requests, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	/* Enumeration can request and release both streams without a user.
	 * Only the subsequent graph Start can take camera ownership. */
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);

		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);

			if (st != NULL) {
				struct device *d = derived_storage(o);
                if (!CFArrayContainsValue(d->streams, CFRangeMake(0, CFArrayGetCount(d->streams)), st)) return ERR_PARAM;
                /* Android's CameraService never streams a sensor for enumeration;
                 * only an opened, configured session does. mediaserverd reserves
                 * streams at boot (no app; logs 407-421 never saw graph=1) and
                 * swaps reservations immediately, so a reservation is bookkeeping
                 * only. Hardware starts from the graph's FigCaptureStream Start. */
                say("stream reserved: camera=%u (no hardware until graph Start)", stream_of(st)->camera->sensor);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)options;
	if (streams && CFGetTypeID(streams) != CFArrayGetTypeID()) return ERR_PARAM;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
    struct device *d = derived_storage(o);
    if (streams != NULL) for (CFIndex i=0; i<CFArrayGetCount(streams); i++) {
        CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams,i);
        if (!CFArrayContainsValue(d->streams,CFRangeMake(0,CFArrayGetCount(d->streams)),st)) return ERR_PARAM;
        struct stream *rs = stream_of(st);
        if (!rs->worker_started && !rs->running && !rs->shadow) {
            say("stream reservation released: camera=%u (never started, no hardware)", rs->camera->sensor);
            continue;
        }
        OSStatus error = stream_stop_reason(st, "device-relinquish-streams"); if (error) return error;
    }
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);
	OSStatus first = 0;

	for (CFIndex i = 0; d->streams != NULL && i < CFArrayGetCount(d->streams); i++) {
		CMBaseObjectRef item = (CMBaseObjectRef)CFArrayGetValueAtIndex(d->streams, i);
#ifdef PLJ110_D93_GRAPH
		struct stream *stream_obj = stream_of(item);
		pthread_mutex_lock(&stream_obj->lock);
		(void)torch_close_locked(stream_obj);
		pthread_mutex_unlock(&stream_obj->lock);
#endif
		OSStatus error = stream_stop_reason(item, "device-invalidate");

		if (!first) first = error;
	}
	return first;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	if (device_invalidate(o)) say("device finalize: stop not confirmed; active worker remains pinned");
	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
#ifdef PLJ110_ENTRY27
	if (d->sync_groups) CFRelease(d->sync_groups);
#endif
}

#ifndef PLJ110_ENTRY27
static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<PLJ110CaptureDevice: physical back and front cameras>"));
}
#endif

#ifdef PLJ110_ENTRY27
static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, NULL, device_copy_property, device_set_property,
	NULL, NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL, NULL, NULL, NULL };
static const struct device_vtable device_vtable = { NULL, &device_base, &device_derived };
#else
static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };
#endif

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus plj110_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
plj110_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	CMBaseObjectRef device = NULL, stream[4]={0};
    uint32_t ready_mask=0;
	struct device *d;

	(void)options;
    if (out) *out = NULL;
    if (atomic_load(&capture_retire_errno)) return ERR_NOT_AVAILABLE;
    int error=plj110_camera_query_mask(&ready_mask);
    if (error || !ready_mask) {
        say("camera discovery rejected: status_errno=%d", error);
        return ERR_NOT_AVAILABLE;
    }
	pthread_once(&media_functions_once, media_functions_init);
	if (!media_functions_usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
    bool have_tele = (ready_mask & (1u << PLJ110_CAMERA_TELEPHOTO)) != 0 &&
        port_telephoto && CFGetTypeID(port_telephoto) == CFStringGetTypeID();
    bool have_uw = (ready_mask & (1u << PLJ110_CAMERA_ULTRAWIDE)) != 0 &&
        port_ultrawide && CFGetTypeID(port_ultrawide) == CFStringGetTypeID();
    const struct camera *cams[4] = { &cameras[0], &cameras[1], NULL, NULL };
    CFStringRef ports[4] = { port_back, port_front, NULL, NULL };
    unsigned count = 2;
    if (have_tele) { cams[count] = &cameras[2]; ports[count] = port_telephoto; count++; }
    if (have_uw)   { cams[count] = &cameras[3]; ports[count] = port_ultrawide; count++; }
    for(unsigned i=0;i<count;i++) {
        stream[i]=stream_create(allocator,cams[i],ports[i]);
        if(!stream[i]) {
            for(unsigned k=0;k<i;k++)CFRelease(stream[k]);
            return ERR_NOT_AVAILABLE;
        }
        stream_of(stream[i])->ready_mask=ready_mask;
    }
    if(derived_create(allocator,&device_vtable,device_class_id(),&device)!=0 || !device) {
        for(unsigned i=0;i<count;i++)CFRelease(stream[i]);
        return ERR_UNSUPPORTED;
    }
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, count, &kCFTypeArrayCallBacks);
	if (d->streams == NULL) {
        for(unsigned i=0;i<count;i++)CFRelease(stream[i]);
		CFRelease(device);
		return ERR_NOT_AVAILABLE;
	}
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
    for(unsigned i=0;i<count;i++)CFRelease(stream[i]);
#ifdef PLJ110_ENTRY27
	d->sync_groups = sync_groups_create(allocator, d->streams);
	if (!d->sync_groups) say("device: singleton synchronization groups unavailable");
#endif
	if (atomic_load(&capture_retire_errno) || plj110_camera_backend_mask() != ready_mask) {
		CFRelease(device);
		return ERR_NOT_AVAILABLE;
	}
	*out = device;
#ifdef PLJ110_D93_GRAPH
	/* Prewarm disabled 2026-12-17: first device_create is boot enumeration,
	 * not Camera launch; relinquish arrives mid cold-start and a failed
	 * speculative start latches first_errno + kernel FAULT, burning the
	 * device before the user opens Camera (evening log: relinquish at
	 * 12.77s, receiver-open EIO at 14.77s, discovery rejected after).
	 * Re-enable only when create is gated to a real session and prewarm
	 * failure is discardable. (void)ready_mask; */
	(void)ready_mask;
#endif
	say("the device made: %u real streams (wide/front%s%s), exclusive physical switching; no fusion",
	    count, have_tele ? "/telephoto" : "", have_uw ? "/ultrawide" : "");
	return 0;
}
