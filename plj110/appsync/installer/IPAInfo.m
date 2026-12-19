// SPDX-License-Identifier: MIT
#import "IPAInfo.h"
#include <sys/stat.h>

// The iPhoneOS SDK exports libarchive but does not ship its headers.
#if __has_include(<archive.h>)
#include <archive.h>
#include <archive_entry.h>
#else
struct archive;
struct archive_entry;
enum { ARCHIVE_OK = 0, ARCHIVE_EOF = 1, AE_IFREG = 0100000 };
extern struct archive *archive_read_new(void);
extern int archive_read_support_format_zip_seekable(struct archive *);
extern int archive_read_open_filename(struct archive *, const char *, size_t);
extern int archive_read_next_header(struct archive *, struct archive_entry **);
extern const char *archive_entry_pathname_utf8(struct archive_entry *);
extern mode_t archive_entry_filetype(struct archive_entry *);
extern int64_t archive_entry_size(struct archive_entry *);
extern ssize_t archive_read_data(struct archive *, void *, size_t);
extern int archive_read_free(struct archive *);
#endif

static NSData *readInfoPlist(struct archive *zip, struct archive_entry *entry) {
    int64_t size = archive_entry_size(entry);
    if (archive_entry_filetype(entry) != AE_IFREG || size <= 0 || size > 4 * 1024 * 1024)
        return nil;

    NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)size];
    uint8_t *bytes = data.mutableBytes;
    for (size_t offset = 0; offset < (size_t)size;) {
        ssize_t count = archive_read_data(zip, bytes + offset, (size_t)size - offset);
        if (count <= 0) return nil;
        offset += (size_t)count;
    }
    uint8_t extra;
    return archive_read_data(zip, &extra, 1) == 0 ? data : nil;
}

NSString *PLJ110IPABundleIdentifier(NSString *path, NSError **error) {
    struct archive *zip = archive_read_new();
    NSString *message = @"无法读取 IPA 压缩包。";
    NSString *identifier = nil;
    @try {
        if (zip && archive_read_support_format_zip_seekable(zip) == ARCHIVE_OK &&
            archive_read_open_filename(zip, path.fileSystemRepresentation, 64 * 1024) == ARCHIVE_OK) {
            NSData *plist = nil;
            struct archive_entry *entry;
            int status;
            while ((status = archive_read_next_header(zip, &entry)) == ARCHIVE_OK) {
                const char *name = archive_entry_pathname_utf8(entry);
                NSString *entryPath = name ? [NSString stringWithUTF8String:name] : nil;
                NSArray<NSString *> *parts = [entryPath componentsSeparatedByString:@"/"];
                if (parts.count != 3 || ![parts[0] isEqualToString:@"Payload"] ||
                    parts[1].length <= 4 || ![parts[1].pathExtension isEqualToString:@"app"] ||
                    ![parts[2] isEqualToString:@"Info.plist"])
                    continue;
                if (plist) {
                    message = @"IPA 包含多个主应用 Info.plist。";
                    break;
                }
                plist = readInfoPlist(zip, entry);
                if (!plist) {
                    message = @"无法读取 IPA 的主应用 Info.plist。";
                    break;
                }
            }
            if (status == ARCHIVE_EOF) {
                id info = plist ? [NSPropertyListSerialization propertyListWithData:plist
                    options:NSPropertyListImmutable format:NULL error:NULL] : nil;
                id bundleID = [info isKindOfClass:NSDictionary.class] ? info[@"CFBundleIdentifier"] : nil;
                if ([bundleID isKindOfClass:NSString.class] && [bundleID length] &&
                    [bundleID rangeOfCharacterFromSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].location == NSNotFound)
                    identifier = bundleID;
                else
                    message = @"IPA 的主应用 Info.plist 缺少有效的 CFBundleIdentifier。";
            }
        }
    } @finally {
        if (zip) archive_read_free(zip);
    }
    if (!identifier && error)
        *error = [NSError errorWithDomain:@"PLJ110Installer.IPA" code:1
            userInfo:@{NSLocalizedDescriptionKey: message}];
    return identifier;
}
