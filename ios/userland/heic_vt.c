/*
 * HEIC PICTURES DECODED BY VIDEOTOOLBOX, NOT BY ITS TILE DECODER. Linked into libhakios-statusbar.dylib (every
 * application) and libhakios-sb.dylib (SpringBoard).
 *
 * No HEIC picture decoded on this phone: ImageIO handed back an image of the right size with not one pixel in it --
 * the App Store's icons (124x124Icon.ApSiOS01-60.heic, every pixel's alpha 0 when CoreAnimation got it), and any
 * HEIC at all, with an alpha plane or without. ImageIO's own complaint was "callDecodeImage: decodeImageImp failed
 * - NULL _blockArray"; under it, CMPhotoDecompressionContainerCreateImageForIndex returned -12902 (kVTParameterErr)
 * without making a single VideoToolbox session.
 *
 * What CMPhoto does: there is no HEVC decoder in hardware here (MobileGestalt's HEVCDecoder8bitSupported is false:
 * no AppleAVD service), so it takes its software path, which goes through VideoToolbox's TILE decompression session
 * (CMPhotoIsTileDecoderAvailable says yes to 'hvc1' unconditionally) -- and that is what fails. A plain
 * VTDecompressionSession decodes the same HEVC in software, whole: a probe made one from the picture's own hvcC
 * and got a 124x124 '420f' frame, 14677 of 15376 pixels non-zero. CMPhoto has the switch for it, a decode option
 * read in CMPhotoDecompressionPluginCreate: kCMPhotoDecompressionOption_UseVTDecompression. With it, the same
 * pictures come back whole -- an icon with an alpha plane 14296 pixels opaque and 844 transparent, as its PNG.
 *
 * So the three ways ImageIO asks CMPhoto for a picture -- the image, its thumbnail, and the asynchronous decode --
 * get UseVTDecompression added to their options (the third argument of each: container, index, options, ...),
 * unless the caller said otherwise. Neither MobileGestalt's answer nor kCMPhotoDecompressionContainerOption_
 * PreferSoftwareCodec changes the choice; AccelerationMode 2 (hardware) still fails, as it should here.
 *
 * ImageIO's calls into CMPhoto go through stubs, so dyld's interposing reaches them; calls inside one shared cache
 * image do not, which is why the fix is here and not at VideoToolbox. CMPhoto is weakly linked: a process without
 * it loses only this.
 */
#include <CoreFoundation/CoreFoundation.h>

extern long CMPhotoDecompressionContainerCreateImageForIndex(void *, void *, void *, void *, void *, void *, void *, void *)
    __attribute__((weak_import));
extern long CMPhotoDecompressionContainerCreateThumbnailImageForIndex(void *, void *, void *, void *, void *, void *, void *,
    void *) __attribute__((weak_import));
extern long CMPhotoDecompressionContainerDecodeImageForIndexAsync(void *, void *, void *, void *, void *, void *, void *,
    void *) __attribute__((weak_import));
extern long CMPhotoDecompressionContainerDecodeImageForIndexAsyncF(void *, void *, void *, void *, void *, void *, void *,
    void *) __attribute__((weak_import));

/* the options with UseVTDecompression in them (a new dictionary, released by the caller), or NULL to pass them as they are */
static CFDictionaryRef
with_vt(void *options)
{
	CFMutableDictionaryRef o;

	if (options != NULL && CFGetTypeID((CFTypeRef)options) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	if (options != NULL && CFDictionaryContainsKey((CFDictionaryRef)options, CFSTR("UseVTDecompression"))) {
		return NULL;
	}
	o = options != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)options) :
	    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (o != NULL) {
		CFDictionarySetValue(o, CFSTR("UseVTDecompression"), kCFBooleanTrue);
	}
	return o;
}

#define HEIC_VT(name) \
static long \
vt_##name(void *a, void *b, void *c, void *d, void *e, void *f, void *g, void *h) \
{ \
	CFDictionaryRef o = with_vt(c); \
	long r = name(a, b, o != NULL ? (void *)o : c, d, e, f, g, h); \
\
	if (o != NULL) { \
		CFRelease(o); \
	} \
	return r; \
}
HEIC_VT(CMPhotoDecompressionContainerCreateImageForIndex)
HEIC_VT(CMPhotoDecompressionContainerCreateThumbnailImageForIndex)
HEIC_VT(CMPhotoDecompressionContainerDecodeImageForIndexAsync)
HEIC_VT(CMPhotoDecompressionContainerDecodeImageForIndexAsyncF)

__attribute__((used)) static struct {
	const void *replacement, *original;
} heic_vt_interposers[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)vt_CMPhotoDecompressionContainerCreateImageForIndex,
	  (const void *)CMPhotoDecompressionContainerCreateImageForIndex },
	{ (const void *)vt_CMPhotoDecompressionContainerCreateThumbnailImageForIndex,
	  (const void *)CMPhotoDecompressionContainerCreateThumbnailImageForIndex },
	{ (const void *)vt_CMPhotoDecompressionContainerDecodeImageForIndexAsync,
	  (const void *)CMPhotoDecompressionContainerDecodeImageForIndexAsync },
	{ (const void *)vt_CMPhotoDecompressionContainerDecodeImageForIndexAsyncF,
	  (const void *)CMPhotoDecompressionContainerDecodeImageForIndexAsyncF },
};
