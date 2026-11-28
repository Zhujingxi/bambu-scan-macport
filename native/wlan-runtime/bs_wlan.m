#import <Foundation/Foundation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <CoreLocation/CoreLocation.h>
#import <CommonCrypto/CommonDigest.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bs_wlan.h"

/* Windows Win32 & WLAN constants used in responses */
enum {
    BS_WIN32_SUCCESS              = 0u,
    BS_WIN32_ERROR_INVALID_PARAM  = 87u,
    BS_WIN32_ERROR_ALREADY_EXISTS = 183u,
    BS_WIN32_ERROR_INVALID_PASSWD = 86u,
    BS_WIN32_ERROR_NOT_FOUND      = 1168u,
    BS_WIN32_ERROR_BAD_PROFILE    = 1206u,
    BS_WIN32_ERROR_NOT_CONNECTED  = 2250u,
    BS_WIN32_ERROR_GEN_FAILURE    = 31u
};

enum {
    BS_WLAN_STATE_CONNECTED    = 1u,
    BS_WLAN_STATE_DISCONNECTED = 4u
};

enum {
    BS_DOT11_BSS_INFRASTRUCTURE = 1u,
    BS_DOT11_BSS_INDEPENDENT    = 2u
};

enum {
    BS_DOT11_AUTH_OPEN          = 1u,
    BS_DOT11_AUTH_SHARED_KEY    = 2u,
    BS_DOT11_AUTH_WPA           = 3u,
    BS_DOT11_AUTH_WPA_PSK       = 4u,
    BS_DOT11_AUTH_RSNA          = 6u,
    BS_DOT11_AUTH_RSNA_PSK      = 7u,
    BS_DOT11_AUTH_WPA3_ENT_192  = 8u,
    BS_DOT11_AUTH_WPA3_SAE      = 9u,
    BS_DOT11_AUTH_OWE           = 10u,
    BS_DOT11_AUTH_WPA3_ENT      = 11u
};

enum {
    BS_DOT11_CIPHER_NONE   = 0u,
    BS_DOT11_CIPHER_WEP40  = 1u,
    BS_DOT11_CIPHER_TKIP   = 2u,
    BS_DOT11_CIPHER_CCMP   = 4u,
    BS_DOT11_CIPHER_WEP104 = 5u,
    BS_DOT11_CIPHER_GCMP   = 8u,
    BS_DOT11_CIPHER_WEP    = 0x101u
};

enum {
    BS_DOT11_PHY_UNKNOWN = 0u,
    BS_DOT11_PHY_OFDM    = 4u, /* 802.11a */
    BS_DOT11_PHY_HRDSSS  = 5u, /* 802.11b */
    BS_DOT11_PHY_ERP     = 6u, /* 802.11g */
    BS_DOT11_PHY_HT      = 7u, /* 802.11n */
    BS_DOT11_PHY_VHT     = 8u, /* 802.11ac */
    BS_DOT11_PHY_HE      = 10u,/* 802.11ax */
    BS_DOT11_PHY_EHT     = 11u /* 802.11be */
};

/* ---------- XML Parser for Windows WLANProfile ---------- */

@interface BsWlanXmlParserDelegate : NSObject <NSXMLParserDelegate>
@property (nonatomic, assign) BOOL hasRootWlanProfile;
@property (nonatomic, assign) BOOL parseError;
@property (nonatomic, copy) NSString *profileName;
@property (nonatomic, copy) NSString *ssidName;
@property (nonatomic, copy) NSString *ssidHex;
@property (nonatomic, copy) NSString *authentication;
@property (nonatomic, copy) NSString *encryption;
@property (nonatomic, copy) NSString *keyMaterial;
@property (nonatomic, strong) NSMutableArray<NSString *> *elementStack;
@property (nonatomic, strong) NSMutableString *currentText;
@end

@implementation BsWlanXmlParserDelegate

- (instancetype)init {
    self = [super init];
    if (self) {
        _elementStack = [NSMutableArray array];
        _currentText = [NSMutableString string];
    }
    return self;
}

- (void)parser:(NSXMLParser *)parser didStartElement:(NSString *)elementName
  namespaceURI:(NSString *)namespaceURI qualifiedName:(NSString *)qName
    attributes:(NSDictionary<NSString *, NSString *> *)attributeDict {
    (void)parser;
    (void)namespaceURI;
    (void)qName;
    (void)attributeDict;
    if ([self.elementStack count] == 0 && [elementName isEqualToString:@"WLANProfile"]) {
        self.hasRootWlanProfile = YES;
    }
    [self.elementStack addObject:elementName];
    [self.currentText setString:@""];
}

- (void)parser:(NSXMLParser *)parser foundCharacters:(NSString *)string {
    (void)parser;
    [self.currentText appendString:string];
}

- (void)parser:(NSXMLParser *)parser didEndElement:(NSString *)elementName
  namespaceURI:(NSString *)namespaceURI qualifiedName:(NSString *)qName {
    (void)parser;
    (void)namespaceURI;
    (void)qName;
    NSString *trimmed = [self.currentText stringByTrimmingCharactersInSet:
                         [NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSArray<NSString *> *stack = self.elementStack;
    NSUInteger n = stack.count;
    if (n == 2 && [stack[0] isEqualToString:@"WLANProfile"] && [elementName isEqualToString:@"name"]) {
        if (!self.profileName) self.profileName = trimmed;
    } else if (n >= 3 && [stack[n - 2] isEqualToString:@"SSID"] && [elementName isEqualToString:@"name"]) {
        if (!self.ssidName) self.ssidName = self.currentText;
    } else if (n >= 3 && [stack[n - 2] isEqualToString:@"SSID"] && [elementName isEqualToString:@"hex"]) {
        if (!self.ssidHex) self.ssidHex = trimmed;
    } else if ([elementName isEqualToString:@"authentication"]) {
        self.authentication = trimmed;
    } else if ([elementName isEqualToString:@"encryption"]) {
        self.encryption = trimmed;
    } else if ([elementName isEqualToString:@"keyMaterial"]) {
        self.keyMaterial = self.currentText;
    }
    if (n > 0) {
        [self.elementStack removeLastObject];
    }
    [self.currentText setString:@""];
}

- (void)parser:(NSXMLParser *)parser parseErrorOccurred:(NSError *)parseError {
    (void)parser;
    (void)parseError;
    self.parseError = YES;
}

@end

/* ---------- Global state & caches ---------- */

static dispatch_queue_t g_wlan_queue = nil;
static NSMutableDictionary<NSString *, NSArray<CWNetwork *> *> *g_scan_cache = nil;

static void bs_wlan_init_once(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_wlan_queue = dispatch_queue_create("com.bambuscan.wlan", DISPATCH_QUEUE_SERIAL);
        g_scan_cache = [NSMutableDictionary dictionary];
    });
}

static void bs_copy_cstr(char *dst, size_t dst_cap, NSString *src) {
    if (!dst || dst_cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    const char *u = src.UTF8String;
    if (!u) return;
    snprintf(dst, dst_cap, "%s", u);
}

static void bs_guid_from_bsd_name(NSString *bsdName, uint8_t out_guid[16]) {
    memset(out_guid, 0, 16);
    if (!bsdName || bsdName.length == 0) return;
    NSString *tagged = [NSString stringWithFormat:@"BambuScan.CoreWLAN.Interface:%@", bsdName];
    NSData *data = [tagged dataUsingEncoding:NSUTF8StringEncoding];
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1(data.bytes, (CC_LONG)data.length, digest);
    /* RFC 4122 v5 bits */
    digest[6] = (uint8_t)((digest[6] & 0x0Fu) | 0x50u);
    digest[8] = (uint8_t)((digest[8] & 0x3Fu) | 0x80u);
    memcpy(out_guid, digest, 16);
}

static NSString *bs_guid_hex(const uint8_t guid[16]) {
    return [NSString stringWithFormat:
            @"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            guid[0], guid[1], guid[2], guid[3],
            guid[4], guid[5], guid[6], guid[7],
            guid[8], guid[9], guid[10], guid[11],
            guid[12], guid[13], guid[14], guid[15]];
}

static BOOL bs_guid_is_zero(const uint8_t guid[16]) {
    for (int i = 0; i < 16; ++i) {
        if (guid[i] != 0) return NO;
    }
    return YES;
}

static uint32_t bs_signal_quality_from_rssi(NSInteger rssi) {
    if (rssi == 0) return 0u;
    NSInteger q = 2 * (rssi + 100);
    if (q < 0) q = 0;
    if (q > 100) q = 100;
    return (uint32_t)q;
}

static uint32_t bs_map_phy_mode(CWPHYMode mode) {
    switch (mode) {
        case kCWPHYMode11a:  return BS_DOT11_PHY_OFDM;
        case kCWPHYMode11b:  return BS_DOT11_PHY_HRDSSS;
        case kCWPHYMode11g:  return BS_DOT11_PHY_ERP;
        case kCWPHYMode11n:  return BS_DOT11_PHY_HT;
        case kCWPHYMode11ac: return BS_DOT11_PHY_VHT;
        case kCWPHYMode11ax: return BS_DOT11_PHY_HE;
        case kCWPHYMode11be: return BS_DOT11_PHY_EHT;
        default:             return BS_DOT11_PHY_UNKNOWN;
    }
}

static void bs_map_security(CWSecurity sec, uint32_t *out_sec_en, uint32_t *out_auth, uint32_t *out_cipher) {
    *out_sec_en = 1u;
    switch (sec) {
        case kCWSecurityNone:
            *out_sec_en = 0u;
            *out_auth = BS_DOT11_AUTH_OPEN;
            *out_cipher = BS_DOT11_CIPHER_NONE;
            break;
        case kCWSecurityWEP:
        case kCWSecurityDynamicWEP:
            *out_auth = BS_DOT11_AUTH_OPEN;
            *out_cipher = BS_DOT11_CIPHER_WEP;
            break;
        case kCWSecurityWPAPersonal:
            *out_auth = BS_DOT11_AUTH_WPA_PSK;
            *out_cipher = BS_DOT11_CIPHER_TKIP;
            break;
        case kCWSecurityWPAPersonalMixed:
        case kCWSecurityWPA2Personal:
        case kCWSecurityPersonal:
        case kCWSecurityWPA3Transition:
            *out_auth = BS_DOT11_AUTH_RSNA_PSK;
            *out_cipher = BS_DOT11_CIPHER_CCMP;
            break;
        case kCWSecurityWPA3Personal:
            *out_auth = BS_DOT11_AUTH_WPA3_SAE;
            *out_cipher = BS_DOT11_CIPHER_CCMP;
            break;
        case kCWSecurityWPAEnterprise:
            *out_auth = BS_DOT11_AUTH_WPA;
            *out_cipher = BS_DOT11_CIPHER_TKIP;
            break;
        case kCWSecurityWPAEnterpriseMixed:
        case kCWSecurityWPA2Enterprise:
        case kCWSecurityEnterprise:
            *out_auth = BS_DOT11_AUTH_RSNA;
            *out_cipher = BS_DOT11_CIPHER_CCMP;
            break;
        case kCWSecurityWPA3Enterprise:
            *out_auth = BS_DOT11_AUTH_WPA3_ENT;
            *out_cipher = BS_DOT11_CIPHER_GCMP;
            break;
        case kCWSecurityOWE:
        case kCWSecurityOWETransition:
            *out_auth = BS_DOT11_AUTH_OWE;
            *out_cipher = BS_DOT11_CIPHER_CCMP;
            break;
        default:
            *out_sec_en = 0u;
            *out_auth = BS_DOT11_AUTH_OPEN;
            *out_cipher = BS_DOT11_CIPHER_NONE;
            break;
    }
}

static CWSecurity bs_network_best_security(CWNetwork *net) {
    static const CWSecurity order[] = {
        kCWSecurityWPA3Personal,
        kCWSecurityWPA3Transition,
        kCWSecurityWPA2Personal,
        kCWSecurityWPAPersonalMixed,
        kCWSecurityWPAPersonal,
        kCWSecurityWPA3Enterprise,
        kCWSecurityWPA2Enterprise,
        kCWSecurityWPAEnterpriseMixed,
        kCWSecurityWPAEnterprise,
        kCWSecurityWEP,
        kCWSecurityOWE,
        kCWSecurityOWETransition,
        kCWSecurityNone
    };
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        if ([net supportsSecurity:order[i]]) {
            return order[i];
        }
    }
    return kCWSecurityUnknown;
}

static void bs_parse_mac(NSString *bssid, uint8_t out_mac[6]) {
    memset(out_mac, 0, 6);
    if (!bssid || bssid.length == 0) return;
    unsigned int b[6] = {0};
    if (sscanf(bssid.UTF8String, "%x:%x:%x:%x:%x:%x",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
        for (int i = 0; i < 6; ++i) {
            out_mac[i] = (uint8_t)b[i];
        }
    }
}

static NSArray<CWInterface *> *bs_get_interfaces(void) {
    CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
    NSArray<CWInterface *> *list = [client interfaces];
    if (list && list.count > 0) {
        return list;
    }
    CWInterface *def = [client interface];
    if (def) {
        return @[def];
    }
    return @[];
}

static CWInterface *bs_find_interface_by_guid(const uint8_t guid[16], uint8_t resolved_guid[16]) {
    NSArray<CWInterface *> *ifaces = bs_get_interfaces();
    BOOL allow_first = bs_guid_is_zero(guid);
    for (CWInterface *iface in ifaces) {
        uint8_t g[16];
        bs_guid_from_bsd_name(iface.interfaceName ?: @"en0", g);
        if (allow_first || memcmp(g, guid, 16) == 0) {
            if (resolved_guid) memcpy(resolved_guid, g, 16);
            return iface;
        }
    }
    return nil;
}

static BOOL bs_is_location_authorized(void) {
    static CLLocationManager *s_loc_mgr = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        s_loc_mgr = [[CLLocationManager alloc] init];
    });
    CLAuthorizationStatus st = [s_loc_mgr authorizationStatus];
    return (st == kCLAuthorizationStatusAuthorizedAlways || (int)st == 3 || (int)st == 4);
}

static void bs_fill_interface_wire(CWInterface *iface, BsWlanInterfaceWire *out) {
    memset(out, 0, sizeof(*out));
    NSString *bsd = iface.interfaceName ?: @"en0";
    bs_guid_from_bsd_name(bsd, out->guid);

    BOOL connected = (iface.ssid != nil || iface.wlanChannel != nil);
    out->state = connected ? BS_WLAN_STATE_CONNECTED : BS_WLAN_STATE_DISCONNECTED;
    out->channel = iface.wlanChannel ? (uint32_t)iface.wlanChannel.channelNumber : 0u;

    bs_copy_cstr(out->bsd_name, sizeof(out->bsd_name), bsd);
    NSString *hw = iface.hardwareAddress;
    NSString *desc = hw.length > 0
        ? [NSString stringWithFormat:@"Apple CoreWLAN Wi-Fi (%@) [%@]", bsd, hw]
        : [NSString stringWithFormat:@"Apple CoreWLAN Wi-Fi (%@)", bsd];
    bs_copy_cstr(out->description, sizeof(out->description), desc);

    if (iface.ssid && iface.ssid.length > 0) {
        bs_copy_cstr(out->current_ssid, sizeof(out->current_ssid), iface.ssid);
    } else if (iface.ssidData && iface.ssidData.length > 0) {
        size_t n = iface.ssidData.length;
        if (n >= sizeof(out->current_ssid)) n = sizeof(out->current_ssid) - 1;
        memcpy(out->current_ssid, iface.ssidData.bytes, n);
        out->current_ssid[n] = '\0';
    } else if (connected) {
        bs_copy_cstr(out->current_ssid, sizeof(out->current_ssid), @"<Hidden/Redacted>");
    }

    bs_parse_mac(iface.bssid, out->bssid);
    out->signal_quality = connected ? bs_signal_quality_from_rssi(iface.rssiValue) : 0u;
    out->phy_type = bs_map_phy_mode(iface.activePHYMode);
    double tx_mbps = iface.transmitRate;
    if (tx_mbps > 0.0) {
        uint32_t kbps = (uint32_t)(tx_mbps * 1000.0);
        out->tx_rate_kbps = kbps;
        out->rx_rate_kbps = kbps;
    }
    bs_map_security(iface.security, &out->security_enabled, &out->auth_algo, &out->cipher_algo);

    bs_parse_mac(iface.hardwareAddress, out->hw_mac);
    out->hw_mac_valid = (hw && hw.length >= 11) ? 1u : 0u;
    out->location_authorized = (bs_is_location_authorized() || (iface.ssid && iface.ssid.length > 0)) ? 1u : 0u;

    if (connected && (!iface.ssid || iface.ssid.length == 0)) {
        static dispatch_once_t loc_warn_once;
        dispatch_once(&loc_warn_once, ^{
            fprintf(stderr,
                    "[bs_wlan] WARNING: Wi-Fi interface %s is connected, but macOS Location Services is redacting SSIDs. "
                    "Location Services permission must be granted for Bambu Scan (macport).app.\n",
                    out->bsd_name);
        });
    }
}

/* ---------- Profile Persistence ---------- */

static NSString *bs_profiles_dir(void) {
    const char *override_dir = getenv("BAMBUSCAN_WLAN_PROFILES_DIR");
    if (!override_dir || !override_dir[0]) {
        override_dir = getenv("BAMBUSCAN_WLAN_PROFILES");
    }
    NSString *dir = nil;
    if (override_dir && override_dir[0]) {
        dir = [NSString stringWithUTF8String:override_dir];
    }
    if (!dir || dir.length == 0) {
        NSString *home = NSHomeDirectory();
        dir = [home stringByAppendingPathComponent:@"Library/Application Support/BambuScan/WlanProfiles"];
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSDictionary *attrs = @{NSFilePosixPermissions: @(0700)};
    [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:attrs error:nil];
    chmod(dir.fileSystemRepresentation, 0700);
    return dir;
}

static NSString *bs_sha256_hex(NSString *str) {
    NSData *d = [str dataUsingEncoding:NSUTF8StringEncoding];
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(d.bytes, (CC_LONG)d.length, digest);
    NSMutableString *hex = [NSMutableString stringWithCapacity:CC_SHA256_DIGEST_LENGTH * 2];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        [hex appendFormat:@"%02x", digest[i]];
    }
    return hex;
}

static NSString *bs_profile_file_path(const uint8_t guid[16], NSString *profileName) {
    NSString *dir = bs_profiles_dir();
    NSString *ghex = bs_guid_hex(guid);
    NSString *nhex = bs_sha256_hex(profileName ?: @"");
    return [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@_%@.json", ghex, nhex]];
}

static BOOL bs_write_file_0600(NSString *path, NSData *data) {
    if (!path || !data) return NO;
    NSString *tmpPath = [path stringByAppendingFormat:@".tmp.%d", getpid()];
    int fd = open(tmpPath.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return NO;
    const uint8_t *bytes = (const uint8_t *)data.bytes;
    size_t off = 0;
    size_t len = (size_t)data.length;
    while (off < len) {
        ssize_t n = write(fd, bytes + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmpPath.fileSystemRepresentation);
            return NO;
        }
        off += (size_t)n;
    }
    fchmod(fd, 0600);
    close(fd);
    if (rename(tmpPath.fileSystemRepresentation, path.fileSystemRepresentation) != 0) {
        unlink(tmpPath.fileSystemRepresentation);
        return NO;
    }
    chmod(path.fileSystemRepresentation, 0600);
    return YES;
}

static NSString *bs_decode_hex_ssid(NSString *hexStr) {
    if (!hexStr || hexStr.length < 2 || (hexStr.length % 2) != 0) return nil;
    NSMutableData *buf = [NSMutableData dataWithCapacity:hexStr.length / 2];
    const char *c = hexStr.UTF8String;
    for (size_t i = 0; c[i] && c[i + 1]; i += 2) {
        if (!isxdigit((unsigned char)c[i]) || !isxdigit((unsigned char)c[i + 1])) return nil;
        char pair[3] = {c[i], c[i + 1], '\0'};
        uint8_t byte = (uint8_t)strtoul(pair, NULL, 16);
        [buf appendBytes:&byte length:1];
    }
    NSString *s = [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding];
    if (!s) {
        s = [[NSString alloc] initWithData:buf encoding:NSISOLatin1StringEncoding];
    }
    return s;
}

static NSDictionary *bs_load_profile_dict(const uint8_t guid[16], NSString *profileName, NSString **outPath) {
    NSString *dir = bs_profiles_dir();
    NSString *exactPath = bs_profile_file_path(guid, profileName);
    NSData *d = [NSData dataWithContentsOfFile:exactPath];
    if (d) {
        NSDictionary *obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
        if ([obj isKindOfClass:[NSDictionary class]]) {
            if (outPath) *outPath = exactPath;
            return obj;
        }
    }
    /* Fallback scan by profile_name (+ matching guid if non-zero) */
    NSString *targetGuidHex = bs_guid_is_zero(guid) ? nil : bs_guid_hex(guid);
    NSArray<NSString *> *files = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil];
    for (NSString *fname in files) {
        if (![fname hasSuffix:@".json"]) continue;
        NSString *p = [dir stringByAppendingPathComponent:fname];
        NSData *fd = [NSData dataWithContentsOfFile:p];
        if (!fd) continue;
        NSDictionary *obj = [NSJSONSerialization JSONObjectWithData:fd options:0 error:nil];
        if (![obj isKindOfClass:[NSDictionary class]]) continue;
        NSString *pName = obj[@"profile_name"];
        NSString *pGuid = obj[@"interface_guid"];
        if (targetGuidHex && ![pGuid isEqualToString:targetGuidHex]) continue;
        if ([pName isEqualToString:profileName]) {
            if (outPath) *outPath = p;
            return obj;
        }
    }
    return nil;
}

static NSArray<NSDictionary *> *bs_list_profiles_for_guid(const uint8_t guid[16]) {
    NSString *dir = bs_profiles_dir();
    BOOL match_all = bs_guid_is_zero(guid);
    NSString *targetGuidHex = bs_guid_hex(guid);
    NSMutableArray<NSDictionary *> *result = [NSMutableArray array];
    NSArray<NSString *> *files = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil]
                                  sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *fname in files) {
        if (![fname hasSuffix:@".json"]) continue;
        NSString *p = [dir stringByAppendingPathComponent:fname];
        NSData *fd = [NSData dataWithContentsOfFile:p];
        if (!fd) continue;
        NSDictionary *obj = [NSJSONSerialization JSONObjectWithData:fd options:0 error:nil];
        if (![obj isKindOfClass:[NSDictionary class]]) continue;
        if (!match_all && ![obj[@"interface_guid"] isEqualToString:targetGuidHex]) continue;
        [result addObject:obj];
    }
    return result;
}

/* ---------- Response helpers ---------- */

static int bs_alloc_resp(const void *src, uint32_t len, void **out_resp, uint32_t *out_resp_len) {
    if (len == 0) {
        *out_resp = NULL;
        *out_resp_len = 0;
        return 0;
    }
    void *buf = malloc(len);
    if (!buf) return -1;
    memcpy(buf, src, len);
    *out_resp = buf;
    *out_resp_len = len;
    return 0;
}

static int bs_return_op(uint32_t bs_status, uint32_t win32_err, uint32_t reason_code,
                        uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    BsWlanOpResp op;
    op.win32_error = win32_err;
    op.reason_code = reason_code;
    *out_status = bs_status;
    if (bs_alloc_resp(&op, sizeof(op), out_resp, out_resp_len) != 0) {
        *out_status = BS_ERR_OUT_OF_MEMORY;
        return -1;
    }
    return 0;
}

/* ---------- Command Handlers ---------- */

static int bs_cmd_enum_interfaces(uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    NSArray<CWInterface *> *ifaces = bs_get_interfaces();
    BsWlanEnumResp resp;
    memset(&resp, 0, sizeof(resp));
    uint32_t n = 0;
    for (CWInterface *iface in ifaces) {
        if (n >= BS_MAX_WLAN_IFACES) break;
        bs_fill_interface_wire(iface, &resp.ifaces[n]);
        n++;
    }
    resp.count = n;
    *out_status = BS_OK;
    if (bs_alloc_resp(&resp, sizeof(resp), out_resp, out_resp_len) != 0) {
        *out_status = BS_ERR_OUT_OF_MEMORY;
        return -1;
    }
    return 0;
}

static int bs_cmd_query_interface(const void *req, uint32_t req_len,
                                  uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < 16u) {
        *out_status = BS_ERR_INVALID_ARGUMENT;
        return -1;
    }
    const uint8_t *guid = (const uint8_t *)req;
    CWInterface *iface = bs_find_interface_by_guid(guid, NULL);
    if (!iface) {
        *out_status = BS_ERR_NOT_FOUND;
        return -1;
    }
    BsWlanInterfaceWire wire;
    bs_fill_interface_wire(iface, &wire);
    *out_status = BS_OK;
    if (bs_alloc_resp(&wire, sizeof(wire), out_resp, out_resp_len) != 0) {
        *out_status = BS_ERR_OUT_OF_MEMORY;
        return -1;
    }
    return 0;
}

static int bs_cmd_scan(const void *req, uint32_t req_len,
                       uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < 16u) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_INVALID_PARAM, 0,
                            out_status, out_resp, out_resp_len);
    }
    uint8_t guid[16];
    memcpy(guid, req, 16);
    uint8_t resolved[16];
    CWInterface *iface = bs_find_interface_by_guid(guid, resolved);
    if (!iface) {
        return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_NOT_FOUND, 0,
                            out_status, out_resp, out_resp_len);
    }

    NSString *targetSsid = nil;
    if (req_len >= sizeof(BsWlanScanReq)) {
        const BsWlanScanReq *sreq = (const BsWlanScanReq *)req;
        if (sreq->ssid_len > 0 && sreq->ssid_len <= sizeof(sreq->ssid)) {
            targetSsid = [[NSString alloc] initWithBytes:sreq->ssid
                                                  length:sreq->ssid_len
                                                encoding:NSUTF8StringEncoding];
        }
    }

    NSError *err = nil;
    NSSet<CWNetwork *> *nets = [iface scanForNetworksWithName:targetSsid
                                                includeHidden:YES
                                                        error:&err];
    if (!nets) {
        /* Fallback to cached results if scan throttled or failed */
        nets = [iface cachedScanResults];
    }
    if (!nets && err) {
        return bs_return_op(BS_ERR_WLAN_ERROR, BS_WIN32_ERROR_GEN_FAILURE, 0,
                            out_status, out_resp, out_resp_len);
    }

    NSArray<CWNetwork *> *sorted = [[nets allObjects] sortedArrayUsingComparator:
        ^NSComparisonResult(CWNetwork *a, CWNetwork *b) {
            if (a.rssiValue > b.rssiValue) return NSOrderedAscending;
            if (a.rssiValue < b.rssiValue) return NSOrderedDescending;
            return NSOrderedSame;
        }];
    NSString *key = iface.interfaceName ?: bs_guid_hex(resolved);
    g_scan_cache[key] = sorted ?: @[];

    return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0, out_status, out_resp, out_resp_len);
}

static int bs_cmd_get_networks(const void *req, uint32_t req_len,
                               uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < 16u) {
        *out_status = BS_ERR_INVALID_ARGUMENT;
        return -1;
    }
    uint8_t guid[16];
    memcpy(guid, req, 16);
    uint8_t resolved[16];
    CWInterface *iface = bs_find_interface_by_guid(guid, resolved);
    if (!iface) {
        *out_status = BS_ERR_NOT_FOUND;
        return -1;
    }

    NSString *key = iface.interfaceName ?: bs_guid_hex(resolved);
    NSArray<CWNetwork *> *nets = g_scan_cache[key];
    if (!nets) {
        NSError *err = nil;
        NSSet<CWNetwork *> *fresh = [iface scanForNetworksWithName:nil includeHidden:YES error:&err];
        if (!fresh) fresh = [iface cachedScanResults];
        nets = fresh ? [fresh allObjects] : @[];
        g_scan_cache[key] = nets;
    }

    NSArray<NSDictionary *> *profiles = bs_list_profiles_for_guid(resolved);
    NSString *currentSsid = iface.ssid;

    BsWlanNetworksResp resp;
    memset(&resp, 0, sizeof(resp));
    uint32_t count = 0;
    uint32_t redacted_idx = 0;

    for (CWNetwork *net in nets) {
        if (count >= BS_MAX_WLAN_NETWORKS) break;
        BsWlanNetworkWire *nw = &resp.networks[count];
        memset(nw, 0, sizeof(*nw));

        NSString *ssidStr = net.ssid;
        if (ssidStr && ssidStr.length > 0) {
            NSData *d = [ssidStr dataUsingEncoding:NSUTF8StringEncoding];
            size_t slen = d ? d.length : 0;
            if (slen > 32) slen = 32;
            if (slen > 0) memcpy(nw->ssid, d.bytes, slen);
            nw->ssid[slen] = '\0';
            nw->ssid_len = (uint32_t)slen;
        } else if (net.ssidData && net.ssidData.length > 0) {
            size_t slen = net.ssidData.length;
            if (slen > 32) slen = 32;
            memcpy(nw->ssid, net.ssidData.bytes, slen);
            nw->ssid[slen] = '\0';
            nw->ssid_len = (uint32_t)slen;
            ssidStr = [[NSString alloc] initWithBytes:nw->ssid length:slen encoding:NSUTF8StringEncoding];
        } else if (net.bssid && net.bssid.length > 0) {
            NSString *syn = [NSString stringWithFormat:@"Redacted-%@", net.bssid];
            bs_copy_cstr(nw->ssid, 33, syn);
            nw->ssid_len = (uint32_t)strlen(nw->ssid);
        } else {
            ++redacted_idx;
            NSString *syn = (redacted_idx == 1)
                ? @"<Hidden/Redacted>"
                : [NSString stringWithFormat:@"<Hidden/Redacted #%u>", redacted_idx];
            bs_copy_cstr(nw->ssid, 33, syn);
            nw->ssid_len = (uint32_t)strlen(nw->ssid);
        }

        nw->bss_type = net.ibss ? BS_DOT11_BSS_INDEPENDENT : BS_DOT11_BSS_INFRASTRUCTURE;
        nw->rssi_dbm = (int32_t)net.rssiValue;
        nw->signal_quality = bs_signal_quality_from_rssi(net.rssiValue);
        CWSecurity sec = bs_network_best_security(net);
        bs_map_security(sec, &nw->security_enabled, &nw->auth_algo, &nw->cipher_algo);
        nw->connectable = 1u;
        nw->channel = net.wlanChannel ? (uint32_t)net.wlanChannel.channelNumber : 0u;

        if (currentSsid && ssidStr && [currentSsid isEqualToString:ssidStr]) {
            nw->flags |= 1u; /* WLAN_AVAILABLE_NETWORK_CONNECTED */
        }
        if (ssidStr && ssidStr.length > 0) {
            for (NSDictionary *prof in profiles) {
                if ([prof[@"ssid"] isEqualToString:ssidStr]) {
                    nw->flags |= 2u; /* WLAN_AVAILABLE_NETWORK_HAS_PROFILE */
                    bs_copy_cstr(nw->profile_name, sizeof(nw->profile_name), prof[@"profile_name"]);
                    break;
                }
            }
        }
        count++;
    }
    resp.count = count;

    *out_status = BS_OK;
    if (bs_alloc_resp(&resp, sizeof(resp), out_resp, out_resp_len) != 0) {
        *out_status = BS_ERR_OUT_OF_MEMORY;
        return -1;
    }
    return 0;
}

static int bs_cmd_set_profile(const void *req, uint32_t req_len,
                              uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < sizeof(BsWlanProfileReq)) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_INVALID_PARAM, 0,
                            out_status, out_resp, out_resp_len);
    }
    const BsWlanProfileReq *preq = (const BsWlanProfileReq *)req;
    if (preq->xml_len == 0 || sizeof(BsWlanProfileReq) + preq->xml_len > req_len) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_BAD_PROFILE, 0x80001u,
                            out_status, out_resp, out_resp_len);
    }

    uint8_t resolved[16];
    CWInterface *iface = bs_find_interface_by_guid(preq->guid, resolved);
    if (!iface) {
        return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_NOT_FOUND, 0,
                            out_status, out_resp, out_resp_len);
    }

    const char *xml_bytes = (const char *)req + sizeof(BsWlanProfileReq);
    size_t xml_str_len = strnlen(xml_bytes, preq->xml_len);
    NSData *xmlData = [NSData dataWithBytes:xml_bytes length:xml_str_len];
    NSString *xmlStr = [[NSString alloc] initWithData:xmlData encoding:NSUTF8StringEncoding];
    if (!xmlStr || xmlStr.length == 0) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_BAD_PROFILE, 0x80002u,
                            out_status, out_resp, out_resp_len);
    }

    BsWlanXmlParserDelegate *delegate = [[BsWlanXmlParserDelegate alloc] init];
    NSXMLParser *parser = [[NSXMLParser alloc] initWithData:xmlData];
    parser.delegate = delegate;
    BOOL parsed = [parser parse];
    if (!parsed || delegate.parseError || !delegate.hasRootWlanProfile) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_BAD_PROFILE, 0x80003u,
                            out_status, out_resp, out_resp_len);
    }

    NSString *profileName = delegate.profileName;
    if ((!profileName || profileName.length == 0) && preq->profile_name[0] != '\0') {
        profileName = [NSString stringWithUTF8String:preq->profile_name];
    }
    NSString *ssid = delegate.ssidName;
    if ((!ssid || ssid.length == 0) && delegate.ssidHex.length > 0) {
        ssid = bs_decode_hex_ssid(delegate.ssidHex);
    }
    if (!profileName || profileName.length == 0 || !ssid || ssid.length == 0) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_BAD_PROFILE, 0x80004u,
                            out_status, out_resp, out_resp_len);
    }

    BOOL overwrite = (preq->flags & 1u) != 0u;
    NSString *filePath = bs_profile_file_path(resolved, profileName);
    if (!overwrite && [[NSFileManager defaultManager] fileExistsAtPath:filePath]) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_ALREADY_EXISTS, 0,
                            out_status, out_resp, out_resp_len);
    }

    NSDictionary *record = @{
        @"interface_guid": bs_guid_hex(resolved),
        @"profile_name": profileName,
        @"ssid": ssid,
        @"authentication": delegate.authentication ?: @"open",
        @"encryption": delegate.encryption ?: @"none",
        @"key_material": delegate.keyMaterial ?: @"",
        @"flags": @(preq->flags >> 1),
        @"xml": xmlStr
    };
    NSData *jsonData = [NSJSONSerialization dataWithJSONObject:record
                                                       options:NSJSONWritingPrettyPrinted
                                                         error:nil];
    if (!jsonData || !bs_write_file_0600(filePath, jsonData)) {
        return bs_return_op(BS_ERR_IO, BS_WIN32_ERROR_GEN_FAILURE, 0,
                            out_status, out_resp, out_resp_len);
    }

    return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0, out_status, out_resp, out_resp_len);
}

static int bs_cmd_get_profile(const void *req, uint32_t req_len,
                              uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < sizeof(BsWlanProfileReq)) {
        *out_status = BS_ERR_INVALID_ARGUMENT;
        return -1;
    }
    const BsWlanProfileReq *preq = (const BsWlanProfileReq *)req;
    uint8_t resolved[16];
    CWInterface *iface = bs_find_interface_by_guid(preq->guid, resolved);
    if (!iface) {
        *out_status = BS_ERR_NOT_FOUND;
        return -1;
    }

    NSString *name = [NSString stringWithUTF8String:preq->profile_name];
    NSDictionary *rec = bs_load_profile_dict(resolved, name, nil);
    if (!rec) {
        *out_status = BS_ERR_NOT_FOUND;
        return -1;
    }

    NSString *xml = rec[@"xml"] ?: @"";
    const char *xml_c = xml.UTF8String ?: "";
    uint32_t xml_len = (uint32_t)strlen(xml_c) + 1u;

    uint32_t total = (uint32_t)sizeof(BsWlanProfileDataResp) + xml_len;
    BsWlanProfileDataResp *resp = (BsWlanProfileDataResp *)calloc(1, total);
    if (!resp) {
        *out_status = BS_ERR_OUT_OF_MEMORY;
        return -1;
    }
    resp->win32_error = BS_WIN32_SUCCESS;
    resp->flags = (uint32_t)[rec[@"flags"] unsignedIntValue];
    resp->granted_access = 0x000F00FFu; /* WLAN_READ_ACCESS | WLAN_WRITE_ACCESS | WLAN_EXECUTE_ACCESS */
    resp->xml_len = xml_len;
    memcpy((char *)resp + sizeof(BsWlanProfileDataResp), xml_c, xml_len);

    *out_status = BS_OK;
    *out_resp = resp;
    *out_resp_len = total;
    return 0;
}

static int bs_cmd_get_profile_list(const void *req, uint32_t req_len,
                                   uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < 16u) {
        *out_status = BS_ERR_INVALID_ARGUMENT;
        return -1;
    }
    const uint8_t *guid = (const uint8_t *)req;
    uint8_t resolved[16];
    CWInterface *iface = bs_find_interface_by_guid(guid, resolved);
    if (!iface) {
        *out_status = BS_ERR_NOT_FOUND;
        return -1;
    }

    NSArray<NSDictionary *> *list = bs_list_profiles_for_guid(resolved);
    BsWlanProfileListResp resp;
    memset(&resp, 0, sizeof(resp));
    uint32_t n = 0;
    for (NSDictionary *rec in list) {
        if (n >= BS_MAX_WLAN_PROFILES) break;
        bs_copy_cstr(resp.profiles[n].profile_name, sizeof(resp.profiles[n].profile_name),
                     rec[@"profile_name"]);
        resp.profiles[n].flags = (uint32_t)[rec[@"flags"] unsignedIntValue];
        n++;
    }
    resp.count = n;
    *out_status = BS_OK;
    if (bs_alloc_resp(&resp, sizeof(resp), out_resp, out_resp_len) != 0) {
        *out_status = BS_ERR_OUT_OF_MEMORY;
        return -1;
    }
    return 0;
}

static int bs_cmd_delete_profile(const void *req, uint32_t req_len,
                                 uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < sizeof(BsWlanProfileReq)) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_INVALID_PARAM, 0,
                            out_status, out_resp, out_resp_len);
    }
    const BsWlanProfileReq *preq = (const BsWlanProfileReq *)req;
    uint8_t resolved[16];
    CWInterface *iface = bs_find_interface_by_guid(preq->guid, resolved);
    if (!iface) {
        return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_NOT_FOUND, 0,
                            out_status, out_resp, out_resp_len);
    }

    NSString *name = [NSString stringWithUTF8String:preq->profile_name];
    NSString *path = nil;
    NSDictionary *rec = bs_load_profile_dict(resolved, name, &path);
    if (!rec || !path) {
        return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_NOT_FOUND, 0,
                            out_status, out_resp, out_resp_len);
    }
    if (![[NSFileManager defaultManager] removeItemAtPath:path error:nil]) {
        return bs_return_op(BS_ERR_IO, BS_WIN32_ERROR_GEN_FAILURE, 0,
                            out_status, out_resp, out_resp_len);
    }
    return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0, out_status, out_resp, out_resp_len);
}

static int bs_cmd_connect(const void *req, uint32_t req_len,
                          uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < sizeof(BsWlanConnectReq)) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_INVALID_PARAM, 0,
                            out_status, out_resp, out_resp_len);
    }
    const BsWlanConnectReq *creq = (const BsWlanConnectReq *)req;
    uint8_t resolved[16];
    CWInterface *iface = bs_find_interface_by_guid(creq->guid, resolved);
    if (!iface) {
        return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_NOT_FOUND, 0,
                            out_status, out_resp, out_resp_len);
    }

    NSString *targetSsid = nil;
    NSString *password = nil;
    if (creq->profile_name[0] != '\0') {
        NSString *pName = [NSString stringWithUTF8String:creq->profile_name];
        NSDictionary *rec = bs_load_profile_dict(resolved, pName, nil);
        if (!rec) {
            return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_BAD_PROFILE, 0x38002u,
                                out_status, out_resp, out_resp_len);
        }
        targetSsid = rec[@"ssid"];
        password = rec[@"key_material"];
        if (password.length == 0) password = nil;
    }
    if ((!targetSsid || targetSsid.length == 0) && creq->ssid_len > 0 && creq->ssid_len <= sizeof(creq->ssid)) {
        targetSsid = [[NSString alloc] initWithBytes:creq->ssid
                                              length:creq->ssid_len
                                            encoding:NSUTF8StringEncoding];
        if (targetSsid.length > 0 && !password) {
            for (NSDictionary *rec in bs_list_profiles_for_guid(resolved)) {
                if ([rec[@"ssid"] isEqualToString:targetSsid]) {
                    NSString *km = rec[@"key_material"];
                    if (km.length > 0) password = km;
                    break;
                }
            }
        }
    }

    if (!targetSsid || targetSsid.length == 0) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_INVALID_PARAM, 0,
                            out_status, out_resp, out_resp_len);
    }

    const char *dry = getenv("BAMBUSCAN_WLAN_DRY_RUN");
    if (dry && strcmp(dry, "1") == 0) {
        const char *dry_ssid = getenv("BAMBUSCAN_WLAN_DRY_RUN_MATCH_SSID");
        if (dry_ssid && strcmp(dry_ssid, targetSsid.UTF8String) == 0) {
            return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0, out_status, out_resp, out_resp_len);
        }
    }

    /* Targeted scan for the requested SSID (does not disturb current live Wi-Fi if absent) */
    NSError *err = nil;
    NSSet<CWNetwork *> *nets = [iface scanForNetworksWithName:targetSsid includeHidden:YES error:&err];
    CWNetwork *matched = nil;
    for (CWNetwork *net in nets) {
        if (net.ssid && [net.ssid isEqualToString:targetSsid]) {
            if (!matched || net.rssiValue > matched.rssiValue) {
                matched = net;
            }
        }
    }
    if (!matched && nets.count >= 1) {
        /* If Location Services redacted net.ssid on a targeted SSID scan, pick strongest-RSSI result */
        BOOL all_redacted = YES;
        CWNetwork *best = nil;
        for (CWNetwork *net in nets) {
            if (net.ssid != nil) {
                all_redacted = NO;
                break;
            }
            if (!best || net.rssiValue > best.rssiValue) {
                best = net;
            }
        }
        if (all_redacted) {
            matched = best;
        }
    }
    if (!matched) {
        return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_NOT_FOUND, 0x38002u,
                            out_status, out_resp, out_resp_len);
    }

    if (dry && strcmp(dry, "1") == 0) {
        return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0, out_status, out_resp, out_resp_len);
    }

    err = nil;
    BOOL ok = [iface associateToNetwork:matched password:password error:&err];
    if (!ok) {
        uint32_t win32 = BS_WIN32_ERROR_GEN_FAILURE;
        uint32_t reason = 0x38014u;
        if (err && [err.domain isEqualToString:CWErrorDomain]) {
            if (err.code == kCWEAPOLErr || err.code == kCWChallengeFailureErr ||
                err.code == kCWInvalidPMKErr || err.code == kCWSupplicantTimeoutErr) {
                win32 = BS_WIN32_ERROR_INVALID_PASSWD;
                reason = 0x48014u; /* password mismatch */
            }
        }
        return bs_return_op(BS_ERR_WLAN_ERROR, win32, reason,
                            out_status, out_resp, out_resp_len);
    }
    return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0, out_status, out_resp, out_resp_len);
}

static int bs_cmd_disconnect(const void *req, uint32_t req_len,
                             uint32_t *out_status, void **out_resp, uint32_t *out_resp_len) {
    if (!req || req_len < 16u) {
        return bs_return_op(BS_ERR_INVALID_ARGUMENT, BS_WIN32_ERROR_INVALID_PARAM, 0,
                            out_status, out_resp, out_resp_len);
    }
    const uint8_t *guid = (const uint8_t *)req;
    CWInterface *iface = bs_find_interface_by_guid(guid, NULL);
    if (!iface) {
        return bs_return_op(BS_ERR_NOT_FOUND, BS_WIN32_ERROR_NOT_FOUND, 0,
                            out_status, out_resp, out_resp_len);
    }

    const char *dry = getenv("BAMBUSCAN_WLAN_DRY_RUN");
    if (dry && strcmp(dry, "1") == 0) {
        return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0x38001u, out_status, out_resp, out_resp_len);
    }

    [iface disassociate];
    return bs_return_op(BS_OK, BS_WIN32_SUCCESS, 0x38001u, out_status, out_resp, out_resp_len);
}

/* ---------- Public Entrypoint ---------- */

int bs_wlan_handle_request(
    uint32_t    cmd,
    const void *req,
    uint32_t    req_len,
    uint32_t   *out_status,
    void      **out_resp,
    uint32_t   *out_resp_len
) {
    if (!out_status || !out_resp || !out_resp_len) {
        return -1;
    }
    __block int rc = -1;
    @autoreleasepool {
        *out_status = BS_ERR_INVALID_ARGUMENT;
        *out_resp = NULL;
        *out_resp_len = 0;

        bs_wlan_init_once();

        dispatch_sync(g_wlan_queue, ^{
            @autoreleasepool {
                (void)[CLLocationManager class];
                switch (cmd) {
                    case BS_CMD_WLAN_ENUM_INTERFACES:
                        rc = bs_cmd_enum_interfaces(out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_QUERY_INTERFACE:
                        rc = bs_cmd_query_interface(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_SCAN:
                        rc = bs_cmd_scan(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_GET_NETWORKS:
                        rc = bs_cmd_get_networks(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_SET_PROFILE:
                        rc = bs_cmd_set_profile(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_GET_PROFILE:
                        rc = bs_cmd_get_profile(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_GET_PROFILE_LIST:
                        rc = bs_cmd_get_profile_list(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_DELETE_PROFILE:
                        rc = bs_cmd_delete_profile(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_CONNECT:
                        rc = bs_cmd_connect(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    case BS_CMD_WLAN_DISCONNECT:
                        rc = bs_cmd_disconnect(req, req_len, out_status, out_resp, out_resp_len);
                        break;
                    default:
                        *out_status = BS_ERR_NOT_SUPPORTED;
                        rc = -1;
                        break;
                }
            }
        });
    }
    return rc;
}

void bs_wlan_free(void *ptr) {
    free(ptr);
}
