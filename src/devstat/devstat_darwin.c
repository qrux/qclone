/* devstat_darwin.c: a disk's counters from IOKit, as iostat reads them. */
#if defined(__APPLE__)

#include "devstat.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <ctype.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <unistd.h>

static int64_t num(CFDictionaryRef d, const char *key)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	const void *v = CFDictionaryGetValue(d, k);
	CFRelease(k);
	int64_t n = 0;
	if (v && CFGetTypeID(v) == CFNumberGetTypeID())
		CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n);
	return n;
}

static void str(CFDictionaryRef d, const char *key, char *out, int out_len)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	const void *v = d ? CFDictionaryGetValue(d, k) : NULL;
	CFRelease(k);
	if (v && CFGetTypeID(v) == CFStringGetTypeID())
		CFStringGetCString((CFStringRef)v, out, out_len, kCFStringEncodingUTF8);
}

static CFTypeRef prop(io_object_t o, const char *key)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFTypeRef v = IORegistryEntryCreateCFProperty(o, k, kCFAllocatorDefault, 0);
	CFRelease(k);
	return v;
}

/* search finds key on o or the nearest entry above it, as the kernel looks
 * up a disk's transfer limits. */
static int64_t search(io_object_t o, const char *key)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFTypeRef v = IORegistryEntrySearchCFProperty(o, kIOServicePlane, k, kCFAllocatorDefault,
	                                              kIORegistryIterateRecursively | kIORegistryIterateParents);
	CFRelease(k);
	int64_t n = 0;
	if (v) {
		if (CFGetTypeID(v) == CFNumberGetTypeID())
			CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n);
		CFRelease(v);
	}
	return n;
}

/* lower lowers *most to x when x is a limit (> 0) under it. */
static void lower(int64_t *most, int64_t x)
{
	if (x > 0 && (*most == 0 || x < *most))
		*most = x;
}

/* max_read is the most bytes one read command below o can carry, from the
 * limits the drivers publish: bytes, blocks of bs bytes, and memory segments
 * (counted a page each, since a buffer's pages needn't be contiguous). 0: none
 * published. */
static int64_t max_read(io_object_t o, int64_t bs, int64_t page)
{
	int64_t most = 0;
	lower(&most, search(o, "IOMaximumByteCountRead"));
	int64_t blocks = search(o, "IOMaximumBlockCountRead");
	if (bs <= 0)
		bs = 512;
	if (blocks > 0)
		lower(&most, blocks * bs);
	int64_t segs = search(o, "IOMaximumSegmentCountRead");
	int64_t seg_bytes = search(o, "IOMaximumSegmentByteCountRead");
	if (segs > 0)
		lower(&most, segs * (seg_bytes > 0 && seg_bytes < page ? seg_bytes : page));
	return most;
}

/* find_driver walks up the IOService plane from the media named bsd (for
 * example disk3s1s1, an APFS volume) to the IOBlockStorageDriver of the
 * physical disk under it, filling in the whole disk's name and what IOKit
 * knows about the device, and the most one read command carries (the lower of
 * the limits seen from the volume, as the file system splits its reads, and
 * from the driver, as it splits them again). Returns the driver (caller
 * releases) or 0. */
static io_object_t find_driver(const char *bsd, devstat_info *info, int64_t page)
{
	int n = DEVSTAT_STR;
	CFMutableDictionaryRef m = IOBSDNameMatching(kIOMainPortDefault, 0, bsd);
	if (!m)
		return 0;
	io_object_t e = IOServiceGetMatchingService(kIOMainPortDefault, m);
	if (e)
		info->max_read = max_read(e, search(e, "Preferred Block Size"), page);
	int64_t bs = 0; /* the disk's own block size, from its whole-disk media: the driver's limits count these */
	while (e) {
		if (IOObjectConformsTo(e, "IOMedia")) {
			CFTypeRef w = prop(e, "Whole");
			if (w && CFGetTypeID(w) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)w)) {
				bs = search(e, "Preferred Block Size");
				CFTypeRef name = prop(e, "BSD Name");
				if (name && CFGetTypeID(name) == CFStringGetTypeID())
					CFStringGetCString((CFStringRef)name, info->name, n, kCFStringEncodingUTF8);
				if (name)
					CFRelease(name);
				/* macOS publishes Unmap on the whole disk's media when it
				 * sends the disk TRIM; a non-Apple SSD without trimforce
				 * has none */
				info->trim_known = true;
				CFTypeRef sf = prop(e, "IOStorageFeatures");
				if (sf && CFGetTypeID(sf) == CFDictionaryGetTypeID()) {
					CFTypeRef u = CFDictionaryGetValue((CFDictionaryRef)sf, CFSTR("Unmap"));
					info->trim = u && CFGetTypeID(u) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)u);
				}
				if (sf)
					CFRelease(sf);
			}
			if (w)
				CFRelease(w);
		}
		if (IOObjectConformsTo(e, "IOBlockStorageDriver")) {
			io_object_t dev = 0;
			if (IORegistryEntryGetParentEntry(e, kIOServicePlane, &dev) == KERN_SUCCESS) {
				CFTypeRef dc = prop(dev, "Device Characteristics");
				if (dc && CFGetTypeID(dc) == CFDictionaryGetTypeID()) {
					str((CFDictionaryRef)dc, "Product Name", info->model, n);
					str((CFDictionaryRef)dc, "Medium Type", info->medium, n);
				}
				if (dc)
					CFRelease(dc);
				CFTypeRef pc = prop(dev, "Protocol Characteristics");
				if (pc && CFGetTypeID(pc) == CFDictionaryGetTypeID())
					str((CFDictionaryRef)pc, "Physical Interconnect", info->interconnect, n);
				if (pc)
					CFRelease(pc);
				IOObjectRelease(dev);
			}
			lower(&info->max_read, max_read(e, bs, page));
			return e;
		}
		io_object_t parent = 0;
		kern_return_t kr = IORegistryEntryGetParentEntry(e, kIOServicePlane, &parent);
		IOObjectRelease(e);
		if (kr != KERN_SUCCESS)
			return 0;
		e = parent;
	}
	return 0;
}

typedef struct {
	io_object_t drv;
	devstat_info info;
} io_disk;

static devstat_info io_info(void *ctx) { return ((io_disk *)ctx)->info; }

static int io_stats(void *ctx, devstat_stats *out, qerr *err)
{
	io_disk *d = ctx;
	CFTypeRef p = d->drv ? prop(d->drv, "Statistics") : NULL;
	if (p && CFGetTypeID(p) != CFDictionaryGetTypeID()) {
		CFRelease(p);
		p = NULL;
	}
	if (!p)
		return qerr_set(err, 0, "%s: no statistics", d->info.name);
	CFDictionaryRef s = (CFDictionaryRef)p;
	devstat_stats st = {
	    .read_bytes = (uint64_t)num(s, "Bytes (Read)"),
	    .write_bytes = (uint64_t)num(s, "Bytes (Write)"),
	    .read_ops = (uint64_t)num(s, "Operations (Read)"),
	    .write_ops = (uint64_t)num(s, "Operations (Write)"),
	    .read_time = num(s, "Total Time (Read)"),
	    .write_time = num(s, "Total Time (Write)"),
	    .read_errors = (uint64_t)num(s, "Errors (Read)"),
	    .write_errors = (uint64_t)num(s, "Errors (Write)"),
	    .read_retries = (uint64_t)num(s, "Retries (Read)"),
	    .write_retries = (uint64_t)num(s, "Retries (Write)"),
	};
	CFRelease(p);
	*out = st;
	return 0;
}

static void io_close(void *ctx)
{
	io_disk *d = ctx;
	if (d->drv)
		IOObjectRelease(d->drv);
	free(d);
}

/* trim_space removes leading and trailing white space in place. */
static void trim_space(char *s)
{
	size_t n = strlen(s), i = 0;
	while (n > 0 && isspace((unsigned char)s[n - 1]))
		n--;
	while (i < n && isspace((unsigned char)s[i]))
		i++;
	memmove(s, s + i, n - i);
	s[n - i] = 0;
}

int devstat_for_path(const char *path, devstat_source *out, qerr *err)
{
	struct statfs fs;
	if (statfs(path, &fs) != 0)
		return ({ char et_[128]; qerr_set(err, errno, "%s", errno_text(errno, et_)); });
	const char *from = fs.f_mntfromname;
	if (!str_has_prefix(from, "/dev/disk"))
		return qerr_set(err, 0, "not on a local disk (%s)", fs.f_fstypename);
	const char *bsd = from + strlen("/dev/");
	io_disk *d = xcalloc(1, sizeof *d);
	d->drv = find_driver(bsd, &d->info, (int64_t)getpagesize());
	if (d->drv == 0) {
		free(d);
		return qerr_set(err, 0, "no block storage driver above %s", from);
	}
	trim_space(d->info.model);
	if (d->info.name[0] == 0)
		snprintf(d->info.name, sizeof d->info.name, "%s", bsd);
	*out = (devstat_source){.ctx = d, .info = io_info, .stats = io_stats, .close = io_close};
	return 0;
}

#endif
