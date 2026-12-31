/*
 * HackiOS Anisette, Store ADI/MD/KBSYNC & FairPlay Loopback Daemon (127.0.0.1:6969)
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#import <Foundation/Foundation.h>
#include <apple_auth/core.hpp>
#include <apple_auth/store_core.hpp>
#include "anisetted_http.h"
#include "authstore_policy.h"
#include "fpdec.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <os/log.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define HK_ANI_PROFILE_NAME     "adi.pb"
#define HK_ANI_STORE_PROF_NAME  "adi.pb"
#define HK_ANI_PROV_CLIENT_INFO "<iPhone15,3> <iOS;18.3;22D63> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
#define HK_ANI_PROV_USER_AGENT  "akd/1.0 CFNetwork/1568.200.51 Darwin/24.1.0"
#define HK_ANI_STORE_UA         "Configurator/2.17 (Macintosh; OS X 15.2; 24C101) AppleWebKit/0620.1.16.11.6"
#define HK_ANI_STORE_FINISH_URL "https://auth.itunes.apple.com/auth/v1/otp/1.5/finish"
#define HK_ANI_DEFAULT_RINFO    "17106176"

static std::atomic<bool> g_stop{false};
static os_log_t g_log = NULL;
static std::atomic<int64_t> g_sapd_dead_until_ms{0};

static void on_sig(int) { g_stop.store(true); }

static int64_t monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return (int64_t)time(NULL) * 1000LL;
	return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void mkdirs_p(const char *path, mode_t mode)
{
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s", path);
	size_t n = strlen(tmp);
	if (n == 0) return;
	if (tmp[n - 1] == '/') tmp[n - 1] = '\0';
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, mode);
			*p = '/';
		}
	}
	(void)mkdir(tmp, mode);
}

static std::string iso_utc_now(void)
{
	time_t t = time(NULL);
	struct tm gmt{};
	gmtime_r(&t, &gmt);
	char buf[32];
	strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &gmt);
	return std::string(buf);
}

static std::string json_escape(const std::string &in)
{
	std::string out;
	out.reserve(in.size() + 8);
	for (unsigned char c : in) {
		if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back((char)c); }
		else if (c == '\n') out += "\\n";
		else if (c == '\r') out += "\\r";
		else if (c == '\t') out += "\\t";
		else if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", (unsigned)c); out += b; }
		else out.push_back((char)c);
	}
	return out;
}

static std::string hex_str(const uint8_t *p, size_t n)
{
	static const char hx[] = "0123456789ABCDEF";
	std::string s;
	s.reserve(n * 2);
	for (size_t i = 0; i < n; i++) {
		s.push_back(hx[(p[i] >> 4) & 0xf]);
		s.push_back(hx[p[i] & 0xf]);
	}
	return s;
}

static bool read_file_vec(const std::string &path, std::vector<uint8_t> &out)
{
	int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	struct stat st{};
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 16 * 1024 * 1024) {
		close(fd);
		return false;
	}
	out.resize((size_t)st.st_size);
	size_t off = 0;
	while (off < out.size()) {
		ssize_t r = read(fd, out.data() + off, out.size() - off);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) { close(fd); return false; }
		off += (size_t)r;
	}
	close(fd);
	return true;
}

static bool write_file_atomic(const std::string &path, const void *data, size_t len, mode_t mode)
{
	std::string tmp = path + ".tmp." + std::to_string((int)getpid());
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0) return false;
	const uint8_t *p = (const uint8_t *)data;
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, p + off, len - off);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) { close(fd); unlink(tmp.c_str()); return false; }
		off += (size_t)w;
	}
	close(fd);
	if (rename(tmp.c_str(), path.c_str()) != 0) {
		unlink(tmp.c_str());
		return false;
	}
	return true;
}

static NSData *https_apple_request(NSString *method, NSString *url_str,
    NSDictionary<NSString *, NSString *> *headers, NSData *body, long *status_out)
{
	if (status_out) *status_out = 0;
	@autoreleasepool {
		NSURL *url = [NSURL URLWithString:url_str];
		if (!url) return nil;
		NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url
		    cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:20.0];
		req.HTTPMethod = method ?: @"GET";
		for (NSString *k in headers) {
			[req setValue:headers[k] forHTTPHeaderField:k];
		}
		if (body.length > 0) req.HTTPBody = body;

		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.URLCache = nil;
		NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

		__block NSData *resp_data = nil;
		__block long http_code = 0;
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		[[sess dataTaskWithRequest:req completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
			(void)e;
			if ([r isKindOfClass:[NSHTTPURLResponse class]]) {
				http_code = (long)[(NSHTTPURLResponse *)r statusCode];
			}
			resp_data = d;
			dispatch_semaphore_signal(sem);
		}] resume];
		dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 22LL * NSEC_PER_SEC));
		[sess finishTasksAndInvalidate];
		if (status_out) *status_out = http_code;
		return resp_data;
	}
}

static bool send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0;
	while (off < len) {
		ssize_t w = send(fd, p + off, len - off, 0);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return false;
		off += (size_t)w;
	}
	return true;
}

static bool forward_local_http(const char *host, uint16_t port, const char *method,
    const char *path, const uint8_t *body, size_t body_len, std::vector<uint8_t> &out)
{
	out.clear();
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return false;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	struct timeval tv{20, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sin{};
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	inet_pton(AF_INET, host, &sin.sin_addr);
	if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
		close(fd);
		return false;
	}
	char hdr[512];
	int hlen = snprintf(hdr, sizeof(hdr),
	    "%s %s HTTP/1.1\r\nHost: %s:%u\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
	    method, path, host, (unsigned)port, body_len);
	if (hlen <= 0 || !send_all(fd, hdr, (size_t)hlen) ||
	    (body && body_len > 0 && !send_all(fd, body, body_len))) {
		close(fd);
		return false;
	}

	std::vector<uint8_t> raw;
	uint8_t buf[4096];
	for (;;) {
		ssize_t r = recv(fd, buf, sizeof(buf), 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		raw.insert(raw.end(), buf, buf + r);
	}
	close(fd);
	const uint8_t *sep = (const uint8_t *)memmem(raw.data(), raw.size(), "\r\n\r\n", 4);
	if (!sep) return false;
	int status = hk_http_resp_status((const char *)raw.data(), (size_t)(sep - raw.data()));
	if (status != 200) return false;
	size_t off = (size_t)(sep - raw.data()) + 4;
	out.assign(raw.begin() + off, raw.end());
	return !out.empty();
}

class AuthStoreEngine {
  public:
	explicit AuthStoreEngine(std::string dir) : dir_(std::move(dir)) {}

	bool init()
	{
		mkdirs_p(dir_.c_str(), 0700);
		mkdirs_p(HACKIOS_AUTH_FP_CRED_DIR, 0700);

		std::vector<uint8_t> hw_bytes;
		if (!read_file_vec(dir_ + "/hardware.id", hw_bytes) || hw_bytes.size() != 20) {
			uint8_t rnd[20]{};
			arc4random_buf(rnd, sizeof(rnd));
			write_file_atomic(dir_ + "/hardware.id", rnd, sizeof(rnd), 0600);
			memcpy(hw_.data(), rnd, 20);
		} else {
			memcpy(hw_.data(), hw_bytes.data(), 20);
		}

		std::vector<uint8_t> guid_bytes;
		if (!read_file_vec(dir_ + "/device.guid", guid_bytes) || guid_bytes.empty()) {
			guid_ = hex_str(hw_.data(), 6);
			guid_.resize(12);
			write_file_atomic(dir_ + "/device.guid", guid_.data(), guid_.size(), 0600);
		} else {
			guid_.assign((const char *)guid_bytes.data(), guid_bytes.size());
		}

		std::vector<uint8_t> gs_blob;
		if (read_file_vec(dir_ + "/" HK_ANI_PROFILE_NAME, gs_blob)) {
			try {
				gs_prof_ = std::make_unique<apple_auth::Profile>(
				    apple_auth::Profile::import_file(gs_blob, hw_, HK_ANI_PROFILE_NAME));
			} catch (...) {
				gs_prof_.reset();
			}
		}
		std::vector<uint8_t> st_blob;
		if (read_file_vec(dir_ + "/store_" HK_ANI_STORE_PROF_NAME, st_blob)) {
			try {
				store_prof_ = std::make_unique<apple_auth::Profile>(
				    apple_auth::Profile::import_file(st_blob, hw_, HK_ANI_STORE_PROF_NAME));
			} catch (...) {
				store_prof_.reset();
			}
		}
		std::vector<uint8_t> ri;
		if (read_file_vec(dir_ + "/rinfo.txt", ri) && !ri.empty()) {
			rinfo_.assign((const char *)ri.data(), ri.size());
		} else {
			rinfo_ = HK_ANI_DEFAULT_RINFO;
		}
		if (hk_fpdec_count_creds(HACKIOS_AUTH_FP_CRED_DIR) > 0) {
			int fd = open(HACKIOS_FP_ARMED_MARKER, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
			if (fd >= 0) close(fd);
		}
		return true;
	}

	std::string local_user_lu() const
	{
		uint8_t digest[32]{};
		hk_fpdec_sha256(hw_.data(), hw_.size(), digest);
		return apple_auth::base64(apple_auth::ByteView(digest, 32));
	}

	bool ensure_gs_provisioned(bool force)
	{
		{
			std::lock_guard<std::mutex> lk(mu_);
			if (!force && gs_prof_) return true;
			if (!force && monotonic_ms() < gs_backoff_until_) return false;
		}
		std::lock_guard<std::mutex> plk(gs_prov_mu_);
		{
			std::lock_guard<std::mutex> lk(mu_);
			if (!force && gs_prof_) return true;
			if (!force && monotonic_ms() < gs_backoff_until_) return false;
		}
		auto mark_fail = [&]() {
			std::lock_guard<std::mutex> lk(mu_);
			gs_backoff_until_ = monotonic_ms() + 10000LL;
			return false;
		};
		NSMutableDictionary<NSString *, NSString *> *hdrs = [@{
			@"User-Agent": @HK_ANI_PROV_USER_AGENT,
			@"X-Mme-Client-Info": @HK_ANI_PROV_CLIENT_INFO,
			@"X-Apple-I-Client-Time": [NSString stringWithUTF8String:iso_utc_now().c_str()],
			@"X-Apple-I-TimeZone": @"UTC",
			@"X-Apple-Locale": @"en_US",
		} mutableCopy];

		long st = 0;
		NSData *bag = https_apple_request(@"GET", @"https://gsa.apple.com/grandslam/GsService2/lookup", hdrs, nil, &st);
		if (st != 200 || !bag.length) return mark_fail();
		NSDictionary *pl = [NSPropertyListSerialization propertyListWithData:bag options:0 format:NULL error:nil];
		NSDictionary *urls = [pl isKindOfClass:[NSDictionary class]] ? pl[@"urls"] : nil;
		NSString *startUrl = urls[@"midStartProvisioning"];
		NSString *endUrl = urls[@"midFinishProvisioning"];
		if (![startUrl isKindOfClass:[NSString class]] || ![endUrl isKindOfClass:[NSString class]]) return mark_fail();

		NSString *startXml = @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict/></dict></plist>";
		NSData *spimResp = https_apple_request(@"POST", startUrl, hdrs,
		    [startXml dataUsingEncoding:NSUTF8StringEncoding], &st);
		if (st != 200 || !spimResp.length) return mark_fail();
		NSDictionary *spl = [NSPropertyListSerialization propertyListWithData:spimResp options:0 format:NULL error:nil];
		NSString *spimB64 = [spl[@"Response"] isKindOfClass:[NSDictionary class]] ? spl[@"Response"][@"spim"] : nil;
		NSData *spim = [spimB64 isKindOfClass:[NSString class]] ?
		    [[NSData alloc] initWithBase64EncodedString:spimB64 options:0] : nil;
		if (!spim.length) return mark_fail();

		try {
			apple_auth::HardwareId hw_snap;
			{ std::lock_guard<std::mutex> lk(mu_); hw_snap = hw_; }
			apple_auth::ProvisioningSession ps(
			    apple_auth::ByteView((const uint8_t *)spim.bytes, spim.length),
			    hw_snap, (uint32_t)time(NULL), apple_auth::ProfilePlatform::mac);
			std::string cpimB64 = apple_auth::base64(ps.request());
			NSString *endXml = [NSString stringWithFormat:
			    @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict>"
			    "<key>cpim</key><string>%s</string></dict></dict></plist>", cpimB64.c_str()];
			NSData *endResp = https_apple_request(@"POST", endUrl, hdrs,
			    [endXml dataUsingEncoding:NSUTF8StringEncoding], &st);
			if (st != 200 || !endResp.length) return mark_fail();
			NSDictionary *epl = [NSPropertyListSerialization propertyListWithData:endResp options:0 format:NULL error:nil];
			NSDictionary *er = [epl[@"Response"] isKindOfClass:[NSDictionary class]] ? epl[@"Response"] : nil;
			NSData *ptm = er[@"ptm"] ? [[NSData alloc] initWithBase64EncodedString:er[@"ptm"] options:0] : nil;
			NSData *tk  = er[@"tk"]  ? [[NSData alloc] initWithBase64EncodedString:er[@"tk"] options:0]  : nil;
			if (!ptm.length || tk.length != 16) return mark_fail();
			apple_auth::Block tkBlk{};
			memcpy(tkBlk.data(), tk.bytes, 16);
			auto prof = ps.finish(apple_auth::ByteView((const uint8_t *)ptm.bytes, ptm.length), tkBlk);
			auto blob = prof.export_file(hw_snap, HK_ANI_PROFILE_NAME);
			NSString *ri = er[@"X-Apple-I-MD-RINFO"];

			std::lock_guard<std::mutex> lk(mu_);
			if ([ri isKindOfClass:[NSString class]] && ri.length > 0) {
				rinfo_ = ri.UTF8String;
				write_file_atomic(dir_ + "/rinfo.txt", rinfo_.data(), rinfo_.size(), 0600);
			}
			write_file_atomic(dir_ + "/" HK_ANI_PROFILE_NAME, blob.data(), blob.size(), 0600);
			gs_prof_ = std::make_unique<apple_auth::Profile>(std::move(prof));
			gs_backoff_until_ = 0;
			return true;
		} catch (const std::exception &ex) {
			os_log_error(g_log, "hackios-anisetted: GSA provision failed: %{public}s", ex.what());
			return mark_fail();
		}
	}

	bool ensure_store_provisioned(bool force)
	{
		{
			std::lock_guard<std::mutex> lk(mu_);
			if (!force && store_prof_) return true;
			if (!force && monotonic_ms() < store_backoff_until_) return false;
		}
		std::lock_guard<std::mutex> plk(store_prov_mu_);
		{
			std::lock_guard<std::mutex> lk(mu_);
			if (!force && store_prof_) return true;
			if (!force && monotonic_ms() < store_backoff_until_) return false;
		}
		auto mark_fail = [&]() {
			std::lock_guard<std::mutex> lk(mu_);
			store_backoff_until_ = monotonic_ms() + 10000LL;
			return false;
		};
		NSMutableDictionary<NSString *, NSString *> *hdrs = [@{
			@"User-Agent": @HK_ANI_PROV_USER_AGENT,
			@"X-Mme-Client-Info": @HK_ANI_PROV_CLIENT_INFO,
			@"X-Apple-I-Client-Time": [NSString stringWithUTF8String:iso_utc_now().c_str()],
			@"X-Apple-I-TimeZone": @"UTC",
			@"X-Apple-Locale": @"en_US",
		} mutableCopy];
		long st = 0;
		NSData *bag = https_apple_request(@"GET", @"https://gsa.apple.com/grandslam/GsService2/lookup", hdrs, nil, &st);
		if (st != 200 || !bag.length) return mark_fail();
		NSDictionary *pl = [NSPropertyListSerialization propertyListWithData:bag options:0 format:NULL error:nil];
		NSString *startUrl = [pl[@"urls"] isKindOfClass:[NSDictionary class]] ? pl[@"urls"][@"midStartProvisioning"] : nil;
		if (![startUrl isKindOfClass:[NSString class]]) return mark_fail();

		NSString *startXml = @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict/></dict></plist>";
		NSData *spimResp = https_apple_request(@"POST", startUrl, hdrs,
		    [startXml dataUsingEncoding:NSUTF8StringEncoding], &st);
		if (st != 200 || !spimResp.length) return mark_fail();
		NSDictionary *spl = [NSPropertyListSerialization propertyListWithData:spimResp options:0 format:NULL error:nil];
		NSString *spimB64 = [spl[@"Response"] isKindOfClass:[NSDictionary class]] ? spl[@"Response"][@"spim"] : nil;
		NSData *spim = [spimB64 isKindOfClass:[NSString class]] ?
		    [[NSData alloc] initWithBase64EncodedString:spimB64 options:0] : nil;
		if (!spim.length) return mark_fail();

		try {
			apple_auth::HardwareId hw_snap;
			std::string guid_snap;
			{ std::lock_guard<std::mutex> lk(mu_); hw_snap = hw_; guid_snap = guid_; }
			apple_auth::ProvisioningSession ps(
			    apple_auth::ByteView((const uint8_t *)spim.bytes, spim.length),
			    hw_snap, (uint32_t)time(NULL), apple_auth::ProfileKind::store);
			std::string cpimB64 = apple_auth::base64(ps.request());
			NSDictionary<NSString *, NSString *> *sh = @{
				@"User-Agent": @HK_ANI_STORE_UA,
				@"Content-Type": @"application/x-apple-plist",
				@"Accept-Language": @"en-US",
			};
			NSString *endXml = [NSString stringWithFormat:
			    @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			    "<plist version=\"1.0\"><dict>"
			    "<key>clientData</key><string>%s</string>"
			    "<key>guid</key><string>%s</string>"
			    "</dict></plist>", cpimB64.c_str(), guid_snap.c_str()];
			NSData *endResp = https_apple_request(@"POST", @HK_ANI_STORE_FINISH_URL, sh,
			    [endXml dataUsingEncoding:NSUTF8StringEncoding], &st);
			if (st != 200 || !endResp.length) return mark_fail();
			NSDictionary *epl = [NSPropertyListSerialization propertyListWithData:endResp options:0 format:NULL error:nil];
			NSData *si = epl[@"settingInfo"] ? [[NSData alloc] initWithBase64EncodedString:epl[@"settingInfo"] options:0] : nil;
			NSData *tk = epl[@"transportKey"] ? [[NSData alloc] initWithBase64EncodedString:epl[@"transportKey"] options:0] : nil;
			if (!si.length || tk.length != 16) return mark_fail();
			apple_auth::Block tkBlk{};
			memcpy(tkBlk.data(), tk.bytes, 16);
			auto prof = ps.finish(apple_auth::ByteView((const uint8_t *)si.bytes, si.length), tkBlk);
			auto blob = prof.export_file(hw_snap, HK_ANI_STORE_PROF_NAME);

			std::lock_guard<std::mutex> lk(mu_);
			write_file_atomic(dir_ + "/store_" HK_ANI_STORE_PROF_NAME, blob.data(), blob.size(), 0600);
			store_prof_ = std::make_unique<apple_auth::Profile>(std::move(prof));
			store_backoff_until_ = 0;
			return true;
		} catch (const std::exception &ex) {
			os_log_error(g_log, "hackios-anisetted: store provision failed: %{public}s", ex.what());
			return mark_fail();
		}
	}

	std::string build_gs_headers_json(bool reprov)
	{
		if (!ensure_gs_provisioned(reprov)) return "";
		std::lock_guard<std::mutex> lk(mu_);
		if (!gs_prof_) return "";
		uint32_t tc = apple_auth::time_counter((int64_t)time(NULL));
		std::string otp = gs_prof_->otp_header(tc);
		std::string mid = gs_prof_->machine_id_header();
		std::string lu = local_user_lu();
		return std::string("{\"X-Apple-I-MD\":\"") + json_escape(otp) +
		    "\",\"X-Apple-I-MD-M\":\"" + json_escape(mid) +
		    "\",\"X-Apple-I-MD-LU\":\"" + json_escape(lu) +
		    "\",\"X-Apple-I-MD-RINFO\":\"" + json_escape(rinfo_) +
		    "\",\"X-Apple-I-Client-Time\":\"" + json_escape(iso_utc_now()) +
		    "\",\"X-Apple-I-SRL-NO\":\"0\"}";
	}

	std::string build_store_headers_json(bool reprov)
	{
		if (!ensure_store_provisioned(reprov)) return "";
		std::lock_guard<std::mutex> lk(mu_);
		if (!store_prof_) return "";
		uint32_t tc = apple_auth::time_counter((int64_t)time(NULL));
		std::string otp = store_prof_->otp_header(tc);
		std::string mid = store_prof_->machine_id_header();
		return std::string("{\"X-Apple-I-MD\":\"") + json_escape(otp) +
		    "\",\"X-Apple-I-MD-M\":\"" + json_escape(mid) +
		    "\",\"X-Apple-I-MD-RINFO\":\"" + json_escape(rinfo_) + "\"}";
	}

	std::string build_health_json()
	{
		std::lock_guard<std::mutex> lk(mu_);
		size_t fp_creds = hk_fpdec_count_creds(HACKIOS_AUTH_FP_CRED_DIR);
		char buf[512];
		snprintf(buf, sizeof(buf),
		    "{\"ok\":true,\"service\":\"darwin-anisetted\",\"vendor\":\"hacki-oss-distributions\","
		    "\"gs_provisioned\":%s,\"store_provisioned\":%s,\"fp_creds\":%zu,\"guid\":\"%s\"}",
		    gs_prof_ ? "true" : "false",
		    store_prof_ ? "true" : "false",
		    fp_creds, guid_.c_str());
		return std::string(buf);
	}

	std::string generate_kbsync_b64(uint64_t dsid)
	{
		apple_auth::HardwareId hw_snap;
		{ std::lock_guard<std::mutex> lk(mu_); hw_snap = hw_; }
		try {
			auto kb = apple_auth::generate_kbsync(dsid, apple_auth::ByteView(hw_snap.data(), 6));
			return apple_auth::base64(kb);
		} catch (...) {
			return "";
		}
	}

	void erase_store_profile()
	{
		std::lock_guard<std::mutex> lk(mu_);
		store_prof_.reset();
		unlink((dir_ + "/store_" HK_ANI_STORE_PROF_NAME).c_str());
	}

  private:
	std::string dir_;
	std::mutex mu_, gs_prov_mu_, store_prov_mu_;
	apple_auth::HardwareId hw_{};
	std::string guid_;
	std::string rinfo_{HK_ANI_DEFAULT_RINFO};
	std::unique_ptr<apple_auth::Profile> gs_prof_;
	std::unique_ptr<apple_auth::Profile> store_prof_;
	int64_t gs_backoff_until_{0};
	int64_t store_backoff_until_{0};
};

static AuthStoreEngine *g_engine = nullptr;

static void send_http(int fd, int status, const char *ct, const void *body, size_t len)
{
	char hdr[512];
	int hn = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 %d %s\r\n"
	    "Content-Type: %s\r\n"
	    "Content-Length: %zu\r\n"
	    "X-HackiOS-AuthStore: 1\r\n"
	    "Connection: close\r\n\r\n",
	    status, hk_http_reason(status), ct, len);
	if (hn > 0) send(fd, hdr, (size_t)hn, 0);
	if (body && len > 0) send(fd, body, len, 0);
}

static void send_json(int fd, int status, const std::string &json)
{
	send_http(fd, status, "application/json", json.data(), json.size());
}

static void handle_client(int cfd)
{
	@autoreleasepool {
		struct timeval tv{25, 0};
		setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

		std::string req_buf;
		char chunk[4096];
		size_t hdr_end = std::string::npos;
		while (req_buf.size() < 16384u) {
			ssize_t r = recv(cfd, chunk, sizeof(chunk), 0);
			if (r < 0 && errno == EINTR) continue;
			if (r <= 0) { close(cfd); return; }
			req_buf.append(chunk, (size_t)r);
			hdr_end = req_buf.find("\r\n\r\n");
			if (hdr_end != std::string::npos) break;
		}
		if (hdr_end == std::string::npos) { close(cfd); return; }

		hk_http_req_t req{};
		if (!hk_parse_http_head(req_buf.data(), hdr_end + 4, &req)) {
			send_json(cfd, 400, "{\"error\":\"bad_request\"}");
			close(cfd);
			return;
		}
		if (req.content_length > 4u * 1024u * 1024u) {
			send_json(cfd, 413, "{\"error\":\"payload_too_large\"}");
			close(cfd);
			return;
		}
		std::string body = req_buf.substr(hdr_end + 4);
		while (body.size() < req.content_length) {
			ssize_t r = recv(cfd, chunk, sizeof(chunk), 0);
			if (r < 0 && errno == EINTR) continue;
			if (r <= 0) break;
			body.append(chunk, (size_t)r);
		}
		if (body.size() > req.content_length) body.resize(req.content_length);

		hk_http_route_t route = hk_classify_route(req.raw_target);
		bool reprov = strstr(req.raw_target, "reprovision") != NULL;

		switch (route) {
		case HK_ROUTE_HEALTH:
			send_json(cfd, 200, g_engine->build_health_json());
			break;
		case HK_ROUTE_GS_HEADERS: {
			std::string j = g_engine->build_gs_headers_json(reprov);
			if (j.empty()) send_json(cfd, 503, "{\"error\":\"gs_provision_failed\"}");
			else           send_json(cfd, 200, j);
			break;
		}
		case HK_ROUTE_STORE_HEADERS: {
			std::string j = g_engine->build_store_headers_json(reprov);
			if (j.empty()) send_json(cfd, 503, "{\"error\":\"store_provision_failed\"}");
			else           send_json(cfd, 200, j);
			break;
		}
		case HK_ROUTE_STORE_ERASE:
			g_engine->erase_store_profile();
			send_json(cfd, 200, "{\"status\":\"erased\"}");
			break;
		case HK_ROUTE_MESCAL_SIGN:
		case HK_ROUTE_ABSINTHE_SIGN:
		case HK_ROUTE_ABSINTHE_HEALTHZ: {
			if (monotonic_ms() < g_sapd_dead_until_ms.load()) {
				send_json(cfd, 503, "{\"error\":\"sapd_unavailable\"}");
				break;
			}
			const char *target = (route == HK_ROUTE_MESCAL_SIGN) ? "/sign" :
			    (route == HK_ROUTE_ABSINTHE_SIGN) ? "/absinthe-sign" : "/absinthe-healthz";
			std::vector<uint8_t> out;
			if (forward_local_http("127.0.0.1", HACKIOS_SAPD_PORT, req.method, target,
			        (const uint8_t *)body.data(), body.size(), out)) {
				send_http(cfd, 200, "application/octet-stream", out.data(), out.size());
			} else {
				g_sapd_dead_until_ms.store(monotonic_ms() + 5000LL);
				send_json(cfd, 503, "{\"error\":\"sapd_unavailable\"}");
			}
			break;
		}
		case HK_ROUTE_FP_STATUS: {
			size_t n = hk_fpdec_count_creds(HACKIOS_AUTH_FP_CRED_DIR);
			char jb[256];
			snprintf(jb, sizeof(jb), "{\"ok\":true,\"armed\":%s,\"creds\":%zu}",
			    n > 0 ? "true" : "false", n);
			send_json(cfd, 200, jb);
			break;
		}
		case HK_ROUTE_FP_IMPORT: {
			char sel[64] = "";
			(void)hk_query_get_param(req.query, "selector", sel, sizeof(sel));
			char saved[PATH_MAX] = "";
			hk_fpdec_err_t rc = hk_fpdec_import_cred_bytes(
			    (const uint8_t *)body.data(), body.size(),
			    HACKIOS_AUTH_FP_CRED_DIR, sel, saved, sizeof(saved));
			if (rc == HK_FPDEC_OK) {
				int afd = open(HACKIOS_FP_ARMED_MARKER, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
				if (afd >= 0) close(afd);
				send_json(cfd, 200, "{\"ok\":true}");
			} else {
				send_json(cfd, 400, std::string("{\"ok\":false,\"err\":\"") + hk_fpdec_err_str(rc) + "\"}");
			}
			break;
		}
		case HK_ROUTE_FP_DECRYPT: {
			char bp[PATH_MAX] = "";
			if (!hk_query_get_param(req.query, "path", bp, sizeof(bp)) && !body.empty()) {
				snprintf(bp, sizeof(bp), "%s", body.c_str());
			}
			hk_fpdec_stats_t st{};
			hk_fpdec_err_t rc = hk_fpdec_decrypt_bundle(bp, HACKIOS_AUTH_FP_CRED_DIR, HK_FPDEC_DEFAULT_LDID, &st);
			char jb[256];
			snprintf(jb, sizeof(jb), "{\"ok\":%s,\"decrypted\":%u,\"failed\":%u,\"pages\":%llu}",
			    rc == HK_FPDEC_OK ? "true" : "false",
			    st.binaries_decrypted, st.binaries_failed, (unsigned long long)st.pages_decrypted);
			send_json(cfd, rc == HK_FPDEC_OK ? 200 : 500, jb);
			break;
		}
		case HK_ROUTE_FP_SCAN: {
			hk_fpdec_stats_t st{};
			hk_fpdec_err_t rc = hk_fpdec_scan_installed(
			    HACKIOS_APPS_CONTAINER_ROOT, HACKIOS_AUTH_FP_CRED_DIR, HK_FPDEC_DEFAULT_LDID, &st);
			char jb[256];
			snprintf(jb, sizeof(jb), "{\"ok\":%s,\"bundles\":%u,\"decrypted\":%u,\"pages\":%llu}",
			    rc == HK_FPDEC_OK ? "true" : "false",
			    st.bundles_scanned, st.binaries_decrypted, (unsigned long long)st.pages_decrypted);
			send_json(cfd, 200, jb);
			break;
		}
		default:
			if (hk_path_matches_endpoint(req.raw_target, "/kbsync")) {
				char dsid_s[32] = "";
				(void)hk_query_get_param(req.query, "dsid", dsid_s, sizeof(dsid_s));
				bool ok = false;
				uint64_t dsid = hk_parse_store_dsid_str(dsid_s, &ok);
				std::string kb = g_engine->generate_kbsync_b64(ok ? dsid : 0ULL);
				if (kb.empty()) send_json(cfd, 500, "{\"error\":\"kbsync_failed\"}");
				else send_json(cfd, 200, std::string("{\"kbsync\":\"") + kb + "\"}");
			} else {
				send_json(cfd, 404, "{\"error\":\"not_found\"}");
			}
			break;
		}
		close(cfd);
	}
}

/* Synchronous mailbox watcher so sandboxed installd can decrypt via .fpdec_req_* */
static void *fpdec_mailbox_thread(void *)
{
	mkdirs_p(HACKIOS_APPS_CONTAINER_ROOT, 0755);
	int kq = kqueue();
	int dirfd = open(HACKIOS_APPS_CONTAINER_ROOT, O_RDONLY | O_EVTONLY | O_CLOEXEC);
	if (kq >= 0 && dirfd >= 0) {
		struct kevent ev{};
		EV_SET(&ev, dirfd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, NULL);
		kevent(kq, &ev, 1, NULL, 0, NULL);
	}
	while (!g_stop.load()) {
		DIR *d = opendir(HACKIOS_APPS_CONTAINER_ROOT);
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (strncmp(de->d_name, ".fpdec_req_", 11) != 0) continue;
				char req_p[PATH_MAX];
				snprintf(req_p, sizeof(req_p), "%s/%s", HACKIOS_APPS_CONTAINER_ROOT, de->d_name);
				std::vector<uint8_t> path_bytes;
				if (read_file_vec(req_p, path_bytes) && !path_bytes.empty()) {
					std::string app_path((const char *)path_bytes.data(), path_bytes.size());
					while (!app_path.empty() && (app_path.back() == '\n' || app_path.back() == '\r'))
						app_path.pop_back();
					hk_fpdec_stats_t st{};
					hk_fpdec_err_t rc = hk_fpdec_decrypt_bundle(app_path.c_str(), HACKIOS_AUTH_FP_CRED_DIR,
					    HK_FPDEC_DEFAULT_LDID, &st);
					if (rc != HK_FPDEC_OK) {
						os_log_error(g_log, "hackios-anisetted: fpdec %{public}s failed: %{public}s",
						    app_path.c_str(), hk_fpdec_err_str(rc));
					}
				}
				unlink(req_p);
				char done_p[PATH_MAX];
				snprintf(done_p, sizeof(done_p), "%s/.fpdec_done_%s", HACKIOS_APPS_CONTAINER_ROOT, de->d_name + 11);
				int fd = open(done_p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
				if (fd >= 0) close(fd);
			}
			closedir(d);
		}
		if (kq >= 0) {
			struct kevent out{};
			struct timespec ts{2, 0};
			kevent(kq, NULL, 0, &out, 1, &ts);
		} else {
			usleep(500000);
		}
	}
	if (dirfd >= 0) close(dirfd);
	if (kq >= 0) close(kq);
	return NULL;
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	g_log = os_log_create("org.hackios.anisetted", "daemon");
	const char *env_dir = getenv("HACKIOS_ANISETTE_DIR");
	std::string state_dir = (env_dir && env_dir[0]) ? env_dir : HACKIOS_AUTH_ADI_DIR;

	AuthStoreEngine eng(state_dir);
	eng.init();
	g_engine = &eng;

	pthread_t mbox_thr{};
	pthread_create(&mbox_thr, NULL, fpdec_mailbox_thread, NULL);

	int sfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sfd < 0) { perror("socket"); return 1; }
	int yes = 1;
	setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
	(void)fcntl(sfd, F_SETFD, FD_CLOEXEC);

	struct sockaddr_in sin{};
	sin.sin_family = AF_INET;
	sin.sin_port = htons(HACKIOS_ANISETTED_PORT);
	inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr);
	if (bind(sfd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(sfd, 64) != 0) {
		os_log_error(g_log, "hackios-anisetted: bind/listen :%u failed errno=%d",
		    (unsigned)HACKIOS_ANISETTED_PORT, errno);
		close(sfd);
		return 1;
	}
	os_log(g_log, "hackios-anisetted: listening on 127.0.0.1:%u", (unsigned)HACKIOS_ANISETTED_PORT);

	while (!g_stop.load()) {
		struct pollfd pfd{sfd, POLLIN, 0};
		int pr = poll(&pfd, 1, 1000);
		if (pr <= 0) continue;
		int cfd = accept(sfd, NULL, NULL);
		if (cfd < 0) continue;
		(void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
		std::thread(handle_client, cfd).detach();
	}
	close(sfd);
	pthread_join(mbox_thr, NULL);
	return 0;
}
