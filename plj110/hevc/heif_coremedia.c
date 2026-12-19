#include "heif_coremedia.h"
#include "heif_items.h"
#include "heif_metadata.h"
#include "hevc_bitstream.h"
#include "vt_image_metadata.h"
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
static OSStatus parse_error(int e)
{
    if (!e) return noErr;
    if (e == ENOMEM) return kVTAllocationFailedErr;
    if (e == ENOTSUP) return kVTVideoDecoderUnsupportedDataFormatErr;
    return kVTVideoDecoderBadDataErr;
}
static int format_catalog(CMVideoFormatDescriptionRef format, const uint8_t *hvcc,
    const struct plj110_hevc_config *original)
{
    CFTypeRef atoms = CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return EBADMSG;
    CFTypeRef value = CFDictionaryGetValue(atoms,CFSTR("hvcC"));
    if (!value || CFGetTypeID(value) != CFDataGetTypeID() || CFDataGetLength(value) <= 0) return EBADMSG;
    const uint8_t *data = CFDataGetBytePtr(value);
    struct plj110_hevc_config generated;
    int e = plj110_hevc_config_parse(data,(size_t)CFDataGetLength(value),&generated);
    if (e) return e;
    if (generated.length_size != original->length_size ||
        generated.parameter_set_count != original->parameter_set_count) return EBADMSG;
    /* CM may reorder arrays, but it must not lose/replace retained parameter
     * sets or change sample framing. Verify identity by type/ID and raw NAL,
     * not hvcC header bytes that CoreMedia is allowed to regenerate. */
    for (unsigned n = 0; n < original->parameter_set_count; n++) {
        const struct plj110_hevc_parameter_set *s = &original->parameter_sets[n];
        unsigned k = 0;
        while (k < generated.parameter_set_count &&
            (generated.parameter_sets[k].type != s->type || generated.parameter_sets[k].id != s->id)) k++;
        if (k == generated.parameter_set_count || generated.parameter_sets[k].bytes != s->bytes ||
            memcmp(hvcc+s->offset,data+generated.parameter_sets[k].offset,s->bytes)) return EBADMSG;
    }
    return 0;
}
static int format_hdr(CMVideoFormatDescriptionRef format, CFDictionaryRef requested)
{
    CFStringRef keys[] = { kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
        kCMFormatDescriptionExtension_ContentLightLevelInfo,
        kCMFormatDescriptionExtension_AmbientViewingEnvironment };
    const CFIndex lengths[] = {24,4,8};
    for (unsigned n = 0; n < 3; n++) {
        CFTypeRef expected = CFDictionaryGetValue(requested,keys[n]);
        CFTypeRef actual = CMFormatDescriptionGetExtension(format,keys[n]);
        if (!expected && !actual) continue;
        if (!expected || !actual || CFGetTypeID(expected) != CFDataGetTypeID() ||
            CFGetTypeID(actual) != CFDataGetTypeID() || CFDataGetLength(expected) != lengths[n] ||
            CFDataGetLength(actual) != lengths[n] ||
            !CFEqual(expected,actual)) return EBADMSG;
    }
    CFStringRef preferred_keys[] = { kCMFormatDescriptionExtension_AlternativeTransferCharacteristics,
        CFSTR("PLJ110PreferredTransferCodePoint") };
    for (unsigned n = 0; n < 2; n++) {
        CFTypeRef expected = CFDictionaryGetValue(requested,preferred_keys[n]);
        CFTypeRef actual = CMFormatDescriptionGetExtension(format,preferred_keys[n]);
        if ((expected || actual) && (!expected || !actual || !CFEqual(expected,actual))) return EBADMSG;
        if (actual && (CFGetTypeID(actual) != (n ? CFNumberGetTypeID() : CFStringGetTypeID()) ||
            (n && CFNumberIsFloatType(actual)))) return EBADMSG;
    }
    return 0;
}
static int format_aspect(CMVideoFormatDescriptionRef format, CFDictionaryRef requested)
{
    CFTypeRef aspect = CFDictionaryGetValue(requested,kCMFormatDescriptionExtension_PixelAspectRatio);
    if (!aspect) return 0; /* Do not invent container provenance for CM/SPS defaults. */
    uint64_t eh, ev, ah, av;
    int e = plj110_hevc_read_pixel_aspect(aspect,&eh,&ev);
    if (!e) e = plj110_hevc_read_pixel_aspect(CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_PixelAspectRatio),&ah,&av);
    if (!e && (!ah || (__uint128_t)eh*av != (__uint128_t)ah*ev)) e = EBADMSG;
    return e;
}
static int request_source_aspect(const struct plj110_heif_image *image, const struct plj110_hevc_vui *vui,
    CFMutableDictionaryRef extensions, enum plj110_heif_aspect_origin *origin)
{
    *origin = PLJ110_HEIF_ASPECT_ABSENT;
    if (image->pixel_aspect_h) { *origin = PLJ110_HEIF_ASPECT_PASP; return 0; }
    if (!vui->present || !vui->aspect_ratio_present || !vui->aspect_ratio_idc) return 0;
    /* The already fully parsed picture VUI carries the actual selected SPS,
     * not a representative catalog entry. Unknown/reserved and zero extended
     * values must not silently become a CM fallback or synthetic square. */
    if ((vui->aspect_ratio_idc > 16 && vui->aspect_ratio_idc != 255) ||
        !vui->sar_width || !vui->sar_height) return ENOTSUP;
    CFDictionaryRef aspect = NULL;
    int e = plj110_hevc_copy_pixel_aspect(vui->sar_width,vui->sar_height,&aspect);
    if (!e) {
        CFDictionarySetValue(extensions,kCMFormatDescriptionExtension_PixelAspectRatio,aspect);
        *origin = PLJ110_HEIF_ASPECT_SELECTED_SPS;
    }
    if (aspect) CFRelease(aspect);
    return e;
}
static int record_source_aspect(CMVideoFormatDescriptionRef format, CFDictionaryRef *info,
    struct plj110_heif_sample_aspect *aspect)
{
    CFTypeRef value = CMFormatDescriptionGetExtension(format,kCMFormatDescriptionExtension_PixelAspectRatio);
    int e = plj110_hevc_read_pixel_aspect(value,&aspect->horizontal,&aspect->vertical);
    if (e) return e;
    if (aspect->origin != PLJ110_HEIF_ASPECT_ABSENT && !aspect->horizontal) return EBADMSG;
    if (aspect->origin == PLJ110_HEIF_ASPECT_ABSENT && aspect->horizontal)
        aspect->origin = PLJ110_HEIF_ASPECT_COREMEDIA;
    CFMutableDictionaryRef d = CFDictionaryCreateMutableCopy(NULL,0,*info);
    int64_t origin = aspect->origin;
    CFNumberRef number = CFNumberCreate(NULL,kCFNumberSInt64Type,&origin);
    if (!d || !number) e = ENOMEM;
    if (!e) {
        if (value) CFDictionarySetValue(d,CFSTR("SourcePixelAspectRatio"),value);
        CFDictionarySetValue(d,CFSTR("SourcePixelAspectOrigin"),number);
        CFStringRef interpretation[] = { CFSTR("absent"),CFSTR("container-pasp"),
            CFSTR("actual-selected-pps-sps-vui"),CFSTR("observed-coremedia-format-only") };
        CFDictionarySetValue(d,CFSTR("SourcePixelAspectInterpretation"),interpretation[aspect->origin]);
        CFRelease(*info); *info = d; d = NULL;
    }
    if (d) CFRelease(d);
    if (number) CFRelease(number);
    return e;
}
OSStatus plj110_heif_copy_item_sample(CFDataRef file, uint32_t id,
    CMSampleBufferRef *out, CFDictionaryRef *info_out, struct plj110_hevc_vui *vui_out,
    struct plj110_hevc_hdr *hdr_out, struct plj110_heif_sample_aspect *aspect_out)
{
    if (!out || !info_out || (void *)out == (void *)info_out) return kVTParameterErr;
    *out = NULL; *info_out = NULL;
    if (vui_out) memset(vui_out,0,sizeof(*vui_out));
    if (hdr_out) memset(hdr_out,0,sizeof(*hdr_out));
    if (aspect_out) memset(aspect_out,0,sizeof(*aspect_out));
    if (!file || CFGetTypeID(file) != CFDataGetTypeID() || CFDataGetLength(file) <= 0) return kVTParameterErr;
    const uint8_t *data = CFDataGetBytePtr(file);
    struct plj110_heif_document *document = NULL;
    struct plj110_heif_image *image = calloc(1,sizeof(*image));
    CFDictionaryRef info = NULL;
    CFMutableDictionaryRef extensions = CFDictionaryCreateMutable(NULL,0,
        &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    CMVideoFormatDescriptionRef format = NULL;
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    uint8_t *au = NULL;
    struct plj110_hevc_config config;
    struct plj110_hevc_vui vui;
    struct plj110_hevc_hdr hdr;
    struct plj110_hevc_irap_picture picture;
    struct plj110_heif_sample_aspect aspect = {0};
    size_t bytes = 0, needed = 0;
    int e = !image || !extensions ? ENOMEM : plj110_heif_open(data,(size_t)CFDataGetLength(file),&document);
    if (!e && !id) e = plj110_heif_primary(document,&id);
    if (!e) e = plj110_heif_get_image(document,id,image);
    if (!e && image->type != PLJ110_HEIF_HVC1) e = ENOTSUP;
    /* Inspect this item's OWN coded syntax before the hardware admission.
     * A monochrome alpha source is one channel, not three fake YUV channels;
     * neither auxl nor pitm supplies its coded depth. Inspection does not
     * grant a grayscale output format or an HEVC associated PRIMARY layer. */
    if (!e) e = plj110_hevc_config_inspect(data+image->hvcc.offset,(size_t)image->hvcc.bytes,&config);
    if (!e && (image->width != config.width || image->height != config.height)) e = EBADMSG;
    if (!e && image->channels) {
        if (image->channels != (config.chroma_format_idc ? 3u : 1u)) e = EBADMSG;
        for (unsigned n = 0; n < image->channels && !e; n++)
            if (image->bit_depth[n] != 8u+(n ? config.bit_depth_chroma_minus8 : config.bit_depth_luma_minus8))
                e = EBADMSG;
    }
    /* Ordinary Main/Main10 native admission remains authoritative. Valid
     * monochrome/RExt inspection MUST NOT become a synthetic hardware sample.
     * Selecting a tagged aux item directly also cannot bypass alpha gates. */
    if (!e) e = plj110_hevc_config_parse(data+image->hvcc.offset,(size_t)image->hvcc.bytes,&config);
    if (!e && image->auxiliary.present) e = ENOTSUP;
    if (!e) e = plj110_heif_read_item(document,id,NULL,0,&bytes);
    if (!e) { au = malloc(bytes); if (!au) e = ENOMEM; }
    if (!e) e = plj110_heif_read_item(document,id,au,bytes,&bytes);
    if (!e) e = plj110_hevc_irap_annexb(&config,data+image->hvcc.offset,au,bytes,NULL,0,&needed,&picture);
    if (!e) e = plj110_hevc_sample_vui(&config,data+image->hvcc.offset,(size_t)image->hvcc.bytes,au,bytes,&vui);
    if (!e) e = plj110_hevc_sample_hdr(&config,data+image->hvcc.offset,(size_t)image->hvcc.bytes,au,bytes,&hdr);
    if (!e) e = plj110_heif_copy_item_info(document,image,&info,extensions);
    if (!e) e = request_source_aspect(image,&vui,extensions,&aspect.origin);
    if (!e) e = plj110_heif_resolve_hdr_extensions(extensions,&hdr);
    CFDictionaryRef resolved = NULL, vui_info = NULL;
    if (!e) e = plj110_heif_resolve_color_extensions(extensions,&vui,&hdr,&resolved);
    if (!e) e = plj110_heif_copy_vui_info(&vui,&vui_info);
    if (!e) {
        CFMutableDictionaryRef record = CFDictionaryCreateMutableCopy(NULL,0,info);
        CFMutableDictionaryRef new_extensions = CFDictionaryCreateMutableCopy(NULL,0,resolved);
        CFMutableDictionaryRef hdr_info = CFDictionaryCreateMutable(NULL,0,
            &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
        int32_t nal_type = (int32_t)picture.nal_type;
        CFNumberRef type = CFNumberCreate(NULL,kCFNumberSInt32Type,&nal_type);
        int32_t sources[4] = { (int32_t)hdr.mastering_sources, (int32_t)hdr.light_sources,
            (int32_t)hdr.ambient_sources, (int32_t)hdr.preferred_sources };
        CFNumberRef source_values[4] = { CFNumberCreate(NULL,kCFNumberSInt32Type,&sources[0]),
            CFNumberCreate(NULL,kCFNumberSInt32Type,&sources[1]),
            CFNumberCreate(NULL,kCFNumberSInt32Type,&sources[2]),
            CFNumberCreate(NULL,kCFNumberSInt32Type,&sources[3]) };
        int32_t preferred_code = (int32_t)hdr.preferred_transfer;
        CFNumberRef preferred_value = hdr.preferred_present ? CFNumberCreate(NULL,kCFNumberSInt32Type,&preferred_code) : NULL;
        if (!record || !new_extensions || !type || !hdr_info || !source_values[0] ||
            !source_values[1] || !source_values[2] || !source_values[3] || (hdr.preferred_present && !preferred_value)) {
            if (record) CFRelease(record);
            if (new_extensions) CFRelease(new_extensions);
            e = ENOMEM;
        } else {
            CFStringRef hdr_keys[] = { kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
                kCMFormatDescriptionExtension_ContentLightLevelInfo,
                kCMFormatDescriptionExtension_AmbientViewingEnvironment };
            for (unsigned n = 0; n < 3; n++) {
                CFTypeRef value = CFDictionaryGetValue(resolved,hdr_keys[n]);
                if (value) CFDictionarySetValue(hdr_info,hdr_keys[n],value);
            }
            CFDictionarySetValue(record,CFSTR("BitstreamVUI"),vui_info);
            CFDictionarySetValue(record,CFSTR("ResolvedColr"),resolved);
            CFDictionarySetValue(record,CFSTR("ResolvedHDRMetadata"),hdr_info);
            CFDictionarySetValue(record,CFSTR("SEIMasteringDisplayPresent"),hdr.mastering_present ? kCFBooleanTrue : kCFBooleanFalse);
            CFDictionarySetValue(record,CFSTR("SEIContentLightPresent"),hdr.light_present ? kCFBooleanTrue : kCFBooleanFalse);
            CFDictionarySetValue(record,CFSTR("SEIAmbientViewingEnvironmentPresent"),hdr.ambient_present ? kCFBooleanTrue : kCFBooleanFalse);
            CFDictionarySetValue(record,CFSTR("SEIPreferredTransferPresent"),hdr.preferred_present ? kCFBooleanTrue : kCFBooleanFalse);
            if (preferred_value) CFDictionarySetValue(record,CFSTR("SEIPreferredTransferCodePoint"),preferred_value);
            CFDictionarySetValue(record,CFSTR("SEIMasteringDisplaySources"),source_values[0]);
            CFDictionarySetValue(record,CFSTR("SEIContentLightSources"),source_values[1]);
            CFDictionarySetValue(record,CFSTR("SEIAmbientViewingEnvironmentSources"),source_values[2]);
            CFDictionarySetValue(record,CFSTR("SEIPreferredTransferSources"),source_values[3]);
            CFDictionarySetValue(record,CFSTR("IRAPNALUnitType"),type);
            CFDictionarySetValue(record,CFSTR("NoOutputOfPriorPicsFlag"),
                picture.no_output_of_prior_pics_flag ? kCFBooleanTrue : kCFBooleanFalse);
            CFRelease(info); info = record;
            CFRelease(extensions); extensions = new_extensions;
        }
        if (hdr_info) CFRelease(hdr_info);
        if (type) CFRelease(type);
        for (unsigned n = 0; n < 4; n++) if (source_values[n]) CFRelease(source_values[n]);
        if (preferred_value) CFRelease(preferred_value);
    }
    if (resolved) CFRelease(resolved);
    if (vui_info) CFRelease(vui_info);
    OSStatus result = parse_error(e);
    if (e) goto done;
    const uint8_t *ps[PLJ110_HEVC_MAX_PARAMETER_SETS];
    size_t sizes[PLJ110_HEVC_MAX_PARAMETER_SETS];
    for (unsigned n = 0; n < config.parameter_set_count; n++) {
        ps[n] = data+image->hvcc.offset+config.parameter_sets[n].offset;
        sizes[n] = config.parameter_sets[n].bytes;
    }
    result = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL,config.parameter_set_count,
        ps,sizes,(int)config.length_size,extensions,&format);
    if (result) goto done;
    CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
    if (dimensions.width != (int32_t)config.width || dimensions.height != (int32_t)config.height) {
        result = kVTVideoDecoderBadDataErr; goto done;
    }
    result = parse_error(format_catalog(format,data+image->hvcc.offset,&config));
    if (!result) result = parse_error(format_hdr(format,extensions));
    if (!result) result = parse_error(format_aspect(format,extensions));
    if (!result) result = parse_error(record_source_aspect(format,&info,&aspect));
    if (result) goto done;
    result = CMBlockBufferCreateWithMemoryBlock(NULL,NULL,bytes,NULL,NULL,0,bytes,0,&block);
    if (!result) result = CMBlockBufferReplaceDataBytes(au,block,0,bytes);
    if (result) goto done;
    CMSampleTimingInfo timing = { .duration = kCMTimeInvalid, .presentationTimeStamp = kCMTimeZero,
        .decodeTimeStamp = kCMTimeInvalid };
    result = CMSampleBufferCreateReady(NULL,block,format,1,1,&timing,1,&bytes,&sample);
    if (!result) {
        *out = sample; sample = NULL; *info_out = info; info = NULL;
        if (vui_out) *vui_out = vui;
        if (hdr_out) *hdr_out = hdr;
        if (aspect_out) *aspect_out = aspect;
    }
done:
    if (sample) CFRelease(sample);
    if (block) CFRelease(block);
    if (format) CFRelease(format);
    if (extensions) CFRelease(extensions);
    if (info) CFRelease(info);
    plj110_heif_close(&document); free(au); free(image);
    return result;
}
OSStatus PLJ110HEIFCopyItemSample(CFDataRef file, uint32_t id,
    CMSampleBufferRef *out, CFDictionaryRef *info_out)
{ return plj110_heif_copy_item_sample(file,id,out,info_out,NULL,NULL,NULL); }
