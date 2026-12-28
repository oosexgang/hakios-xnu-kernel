/*
 * Darwin GSI: whatever GPU the phone has through its own Vulkan driver, for Arcturus Engine (gsi_gpu.h,
 * GSI_GPU_KIND_VULKAN).
 *
 * The engine records what is to be drawn as streams (userland/arcturus/vulkan/stream.hpp) and its driver of Vulkan's plays them
 * (userland/arcturus/vulkan/driver/, which is linked in here). This file is what is Android's in it: the region, a buffer of
 * Android's the GPU, gpud and every process of the machine see; and the channels, each call of a process handed to its
 * side here (arcturus::engine::vulkan::Served, a VkDevice of its own) with the kernel's help to put its memory into it.
 *
 * DARWIN_VULKAN_REGION_MB: the region's size. DARWIN_VULKAN_PIPELINES: the file the driver's compiled pipelines are kept
 * in from one start to the next (none: they are not).
 */
#include <android/hardware_buffer.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "gpud.h"
#include "gsi_gpu.h"
#include "vulkan/driver/replay.hpp"

namespace vk = arcturus::engine::vulkan;

static_assert(GSI_GPU_VULKAN_CLIENT == vk::kWireClient && GSI_GPU_VULKAN_VERSION == vk::kWireVersion, "the engine's wire");
static_assert(vk::kWireMost <= GSI_GPU_STRUCT_MAX, "a call carries what the engine sends with one");

namespace {

constexpr uint64_t REGION_DEFAULT_MB = 384;
constexpr int32_t kSuccess = 0;
constexpr int32_t kNotReady = (int32_t)0xe00002d8;
constexpr int32_t kUnsupported = (int32_t)0xe00002c7;
constexpr int32_t kBadArgument = (int32_t)0xe00002c2;
constexpr int32_t kNotOpen = (int32_t)0xe00002cd;

void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	fprintf(stderr, "darwin-gpud: vulkan: %s\n", line);
}

/* --- the region ----------------------------------------------------------------------------------------------- */

struct Memory {
	int fd = -1;
	uint8_t *at = nullptr;
	AHardwareBuffer *buffer = nullptr;
};
std::unique_ptr<vk::Region> region;
vk::Compiled compiled;                  /* the pipelines of every process's device */

/* the memory of a buffer of Android's: the first descriptor of its handle, which only a socket gives away */
int
descriptor_of(AHardwareBuffer *b)
{
	int s[2], fd = -1;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, s) != 0) {
		return -1;
	}
	if (AHardwareBuffer_sendHandleToUnixSocket(b, s[0]) == 0) {
		char data[4096], cbuf[CMSG_SPACE(16 * sizeof(int))];
		struct iovec iov = { data, sizeof(data) };
		struct msghdr m = {};
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = cbuf;
		m.msg_controllen = sizeof(cbuf);
		if (recvmsg(s[1], &m, MSG_CMSG_CLOEXEC | MSG_DONTWAIT) > 0) {
			for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c != nullptr; c = CMSG_NXTHDR(&m, c)) {
				if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
					continue;
				}
				for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
					int got;
					memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
					if (fd < 0) {
						fd = got;
					} else {
						close(got);
					}
				}
			}
		}
	}
	close(s[0]);
	close(s[1]);
	return fd;
}

void
let_go(Memory *m, uint64_t bytes)
{
	if (m->at != nullptr) {
		munmap(m->at, bytes);
	}
	if (m->fd >= 0) {
		close(m->fd);
	}
	if (m->buffer != nullptr) {
		AHardwareBuffer_release(m->buffer);
	}
	*m = Memory();
}

/*
 * BYTES that a process can map by a descriptor and a GPU can be given: as a buffer of Android's whose processor side is
 * used as USAGE says, or (0) as a file of memory, which a driver takes by its address.
 */
bool
make(uint64_t bytes, uint64_t usage, Memory *m)
{
	if (usage != 0) {
		AHardwareBuffer_Desc d = {};
		d.width = (uint32_t)bytes;
		d.height = d.layers = 1;
		d.format = AHARDWAREBUFFER_FORMAT_BLOB;
		d.usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | usage;
		if (AHardwareBuffer_allocate(&d, &m->buffer) != 0) {
			m->buffer = nullptr;
			return false;
		}
		m->fd = descriptor_of(m->buffer);
	} else {
		m->fd = memfd_create("darwin-vulkan", MFD_CLOEXEC);
		if (m->fd >= 0 && ftruncate(m->fd, (off_t)bytes) != 0) {
			return false;
		}
	}
	if (m->fd < 0) {
		return false;
	}
	/*
	 * (the processes map the descriptor, and so does this: what the GPU is tried with is what they will see. On a whole
	 * 64 KB, as the driver is promised)
	 */
	const uint64_t whole = vk::Region::kPage;
	void *room = mmap(nullptr, bytes + whole, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (room == MAP_FAILED) {
		return false;
	}
	const uintptr_t from = (uintptr_t)room, at = (from + whole - 1) / whole * whole;
	if (at != from) {
		munmap(room, at - from);
	}
	munmap((void *)(at + bytes), from + whole - at);
	m->at = (uint8_t *)at;
	if (mmap(m->at, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, m->fd, 0) == MAP_FAILED) {
		return false;
	}
	return true;
}

/* --- the pipelines' file ------------------------------------------------------------------------------------------ */

void
read_pipelines(const char *path)
{
	std::vector<uint8_t> file;
	FILE *f = fopen(path, "re");
	if (f == nullptr) {
		return;
	}
	uint8_t part[65536];
	for (size_t n; file.size() <= vk::Compiled::kMost && (n = fread(part, 1, sizeof(part), f)) != 0;) {
		file.insert(file.end(), part, part + n);
	}
	fclose(f);
	say("%s: %zu KB of compiled pipelines%s", path, file.size() >> 10, compiled.take(file) ? "" : ", not whole: compiled anew");
}

/* (its own thread) written five seconds after a change, with whatever else has come by then; whole, or not at all */
void *
write_pipelines(void *arg)
{
	const std::string path = (const char *)arg, next = path + ".next";
	uint64_t written = 0;
	(void)compiled.have(&written);
	for (;;) {
		compiled.waitPast(written);
		sleep(5);
		(void)compiled.have(&written);
		const std::vector<uint8_t> file = compiled.file();
		const int fd = open(next.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		size_t done = 0;
		for (ssize_t n; fd >= 0 && done < file.size() && (n = write(fd, file.data() + done, file.size() - done)) > 0;) {
			done += (size_t)n;
		}
		const bool whole = fd >= 0 && done == file.size() && fsync(fd) == 0;
		if (fd >= 0) {
			close(fd);
		}
		if (!whole || rename(next.c_str(), path.c_str()) != 0) {
			say("%s: %s", path.c_str(), strerror(errno));
			unlink(next.c_str());
			return nullptr;
		}
	}
}

/* --- the processes ---------------------------------------------------------------------------------------------- */

struct Client {
	int pid;
	std::string name;
	std::mutex calls;               /* one at a time: a close waits for the call before it */
	std::unique_ptr<vk::Served> served;
	uint64_t window = 0;            /* where the region would be in the process; what is its own is mapped there */
	uint32_t refused = 0;
};
std::mutex mu;
std::map<uint64_t, std::shared_ptr<Client>> clients;    /* (mu) */

int32_t
upcall(int fd, uint32_t kind, std::initializer_list<uint64_t> in, uint64_t *out)
{
	gsi_gpu_msg m = {}, r;
	m.magic = GSI_GPU_MAGIC;
	m.op = GSI_GPU_UPCALL;
	m.selector = kind;
	m.nscalars = (uint16_t)in.size();
	size_t n = 0;
	for (const uint64_t a : in) {
		m.a[n++] = a;
	}
	if (send(fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m) || recv(fd, &r, sizeof(r), 0) != (ssize_t)sizeof(r) ||
	    r.magic != GSI_GPU_MAGIC || r.op != GSI_GPU_UPRET) {
		say("upcall %u: no answer from the kernel", kind);
		return kNotReady;
	}
	if (out != nullptr) {
		*out = r.a[0];
	}
	return r.ret;
}

/* parts of the region in the process whose call is on the channel FD */
struct Mapper final : vk::Served::Mapper {
	Mapper(Client *client, int channel) : c(client), fd(channel) {}
	bool
	map(uint64_t at, uint64_t bytes, uint64_t *address) override
	{
		if (c->window == 0 && upcall(fd, GSI_GPU_UP_RESERVE, { region->is().bytes, vk::Region::kPage }, &c->window) != kSuccess) {
			c->window = 0;
			return false;
		}
		*address = c->window + at;
		return upcall(fd, GSI_GPU_UP_MAP, { *address, at, bytes, GSI_GPU_MAP_WRITE }, nullptr) == kSuccess;
	}
	bool
	unmap(uint64_t, uint64_t bytes, uint64_t address) override
	{
		/* (no window: the process is ending, and what it had mapped went with it) */
		const int32_t r = upcall(fd, GSI_GPU_UP_UNMAP, { address, bytes }, nullptr);
		return r == kSuccess || r == kNotOpen;
	}
	Client *c;
	int fd;
};

std::shared_ptr<Client>
find(uint64_t id, bool take)
{
	std::lock_guard<std::mutex> g(mu);
	const auto it = clients.find(id);
	if (it == clients.end()) {
		return nullptr;
	}
	std::shared_ptr<Client> c = it->second;
	if (take) {
		clients.erase(it);
	}
	return c;
}

int32_t
call(Client *c, int fd, const gsi_gpu_msg &m, const void *data, gsi_gpu_msg *out, std::string *answer)
{
	Mapper mapper(c, fd);
	std::string why;

	if (c->served == nullptr) {
		return kNotOpen;
	}
	if (!c->served->answer((vk::Ask)m.selector, m.a, m.nscalars, data, m.bytes, mapper, out->a, answer, &why)) {
		if (c->refused++ < 8) {
			say("%s (%d): call %u refused: %s", c->name.c_str(), c->pid, m.selector, why.c_str());
		}
		/* who holds the region, when memory runs out */
		if (why.find("no room") != std::string::npos) {
			std::lock_guard<std::mutex> g(mu);
			for (const auto &entry : clients) {
				const std::shared_ptr<Client> cl = entry.second;
				if (cl->served != nullptr) {
					say("%s (%d): holds %" PRIu64 " MB of the region", cl->name.c_str(), cl->pid, cl->served->held() >> 20);
				}
			}
		}
		return kBadArgument;
	}
	if (m.selector == (uint32_t)vk::Ask::kOpen) {
		say("%s (%d) draws with %s", c->name.c_str(), c->pid, c->served->device());
	} else if (out->a[0] == 0 && !answer->empty() && c->refused++ < 8) {
		say("%s (%d): not all of it drawn: %s", c->name.c_str(), c->pid, answer->c_str());
	}
	out->nscalars = 2;
	return kSuccess;
}

void *
channel_main(void *arg)
{
	const int fd = (int)(intptr_t)arg;
	/* (a stream is of 64-bit words, and the header is a whole number of them) */
	static_assert(sizeof(gsi_gpu_msg) % 8 == 0, "what follows it is aligned");
	std::vector<uint64_t> buf((sizeof(gsi_gpu_msg) + GSI_GPU_STRUCT_MAX) / 8);
	std::string answer;
	for (;;) {
		const ssize_t n = recv(fd, buf.data(), 8 * buf.size(), MSG_TRUNC);
		if (n == 0 || (n < 0 && errno != EINTR)) {
			return nullptr;         /* (the launcher went) */
		}
		gsi_gpu_msg m;
		if (n < (ssize_t)sizeof(m)) {
			continue;
		}
		memcpy(&m, buf.data(), sizeof(m));
		if (m.magic != GSI_GPU_MAGIC) {
			continue;
		}
		const void *data = (const uint8_t *)buf.data() + sizeof(m);
		gsi_gpu_msg out = {};
		out.magic = GSI_GPU_MAGIC;
		out.op = GSI_GPU_RETURN;
		out.client = m.client;
		answer.clear();
		if (m.nscalars > GSI_GPU_SCALARS || (size_t)n != sizeof(m) + m.bytes) {
			out.ret = kBadArgument;
		} else if (m.op == GSI_GPU_OPEN) {
			if (m.selector == GSI_GPU_VULKAN_CLIENT) {
				auto c = std::make_shared<Client>();
				c->pid = m.pid;
				c->name.assign((const char *)data, m.bytes < 63 ? m.bytes : 63);
				c->served = std::make_unique<vk::Served>(nullptr, *region);
				std::lock_guard<std::mutex> g(mu);
				clients[m.client] = c;
				out.ret = kSuccess;
			} else {
				out.ret = kUnsupported;
			}
		} else if (m.op == GSI_GPU_CLOSE) {
			if (const std::shared_ptr<Client> c = find(m.client, true)) {
				std::lock_guard<std::mutex> g(c->calls);
				/* (out of the process first: then what it held is anybody's) */
				(void)upcall(fd, GSI_GPU_UP_RELEASE, { 0 }, nullptr);
				c->served = nullptr;
			}
			out.ret = kSuccess;
		} else if (m.op == GSI_GPU_CALL) {
			const std::shared_ptr<Client> c = find(m.client, false);
			if (c != nullptr) {
				std::lock_guard<std::mutex> g(c->calls);
				out.ret = call(c.get(), fd, m, data, &out, &answer);
			} else {
				out.ret = kNotOpen;
			}
		} else {
			continue;
		}
		out.bytes = (uint32_t)(answer.size() < m.out_bytes ? answer.size() : m.out_bytes);
		struct iovec iov[2] = { { &out, sizeof(out) }, { answer.data(), out.bytes } };
		struct msghdr mh = {};
		mh.msg_iov = iov;
		mh.msg_iovlen = out.bytes != 0 ? 2 : 1;
		(void)sendmsg(fd, &mh, MSG_NOSIGNAL);
	}
}

} // namespace

/*
 * The region made and tried on the GPU (serve.hpp, regionWorks): its descriptor, or -1. The first of three kinds of memory
 * that works is taken: a buffer of Android's the processors cache, which a GPU that sees their caches can be given; one they
 * do not; and a file of memory taken by its address.
 */
static int
make_region()
{
	static const struct {
		const char *what;
		uint64_t usage;
	} kinds[] = {
		{ "a buffer of Android's", AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN },
		{ "a buffer of Android's the processors seldom read", AHARDWAREBUFFER_USAGE_CPU_READ_RARELY | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY },
		{ "a file of memory", 0 },
	};
	const char *s = getenv("DARWIN_VULKAN_REGION_MB");
	const uint64_t mb = s != nullptr ? strtoull(s, nullptr, 0) : REGION_DEFAULT_MB, bytes = mb << 20;

	if (mb < 16 || mb >= GSI_GPU_REGION_MAX >> 20) {
		say("a region of %" PRIu64 " MB is not to be had (16 MB to %llu MB)", mb, (GSI_GPU_REGION_MAX >> 20) - 1);
		return -1;
	}
	for (const auto &kind : kinds) {
		Memory m;
		std::string device, why;

		if (!make(bytes, kind.usage, &m)) {
			say("%" PRIu64 " MB of %s: %s", mb, kind.what, strerror(errno));
			let_go(&m, bytes);
			continue;
		}
		vk::Given given = { m.at, bytes, m.buffer, nullptr };
		if (!vk::regionWorks(nullptr, given, &device, &why)) {
			say("%s: %s", kind.what, why.c_str());
			let_go(&m, bytes);
			continue;
		}
		given.compiled = &compiled;
		region = std::make_unique<vk::Region>(given);
		say("%s; the region: %" PRIu64 " MB, %s", device.c_str(), mb, kind.what);
		return m.fd;
	}
	return -1;
}

int
vulkan_start(int channels, uint64_t *region_size)
{
	const int fd = make_region();

	if (fd < 0) {
		return -1;
	}
	/* (the mark of a build whose per-process cap is the whole region, not half) */
	say("a process may hold %s of the region of %" PRIu64 " MB",
	    getenv("DARWIN_VULKAN_PROCESS_MB") != nullptr ? "DARWIN_VULKAN_PROCESS_MB MB" : "the whole",
	    region->is().bytes >> 20);
	if (const char *path = getenv("DARWIN_VULKAN_PIPELINES")) {
		pthread_t t;
		read_pipelines(path);
		pthread_create(&t, nullptr, write_pipelines, (void *)path);
	}
	for (int i = 0; i < channels; i++) {
		pthread_t t;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		/* (a driver compiles its shaders on the caller's stack) */
		pthread_attr_setstacksize(&attr, 1024 * 1024);
		if (pthread_create(&t, &attr, channel_main, (void *)(intptr_t)(GSI_GPU_GPUD_CHANNEL_FD + i)) != 0) {
			say("channel %d has no thread", i);
		}
		pthread_attr_destroy(&attr);
	}
	*region_size = region->is().bytes;
	return fd;
}

/*
 * darwin-gpud --try SCENES: no kernel and no iOS, only whether the phone's driver draws the engine's test scenes as they
 * should come out (userland/arcturus/vulkan/driver/replay.hpp). 0: every one of them; else 1. The report is on the standard output.
 */
int
vulkan_try(const char *path)
{
	std::vector<uint8_t> file;
	std::string why;
	unsigned scenes = 0, same = 0, near = 0, wrong = 0, refused = 0, others = 0;

	FILE *f = fopen(path, "re");
	if (f == nullptr) {
		say("%s: %s", path, strerror(errno));
		return 1;
	}
	uint8_t part[65536];
	for (size_t n; (n = fread(part, 1, sizeof(part), f)) != 0;) {
		file.insert(file.end(), part, part + n);
	}
	fclose(f);
	if (make_region() < 0) {
		printf("this phone's Vulkan driver cannot be used\n");
		return 1;
	}
	std::unique_ptr<vk::Link> link = vk::openOverRegion(nullptr, *region, &why);
	if (link == nullptr) {
		printf("%s\n", why.c_str());
		return 1;
	}
	const vk::Caps &c = link->caps();
	printf("%s: has %#x, shaders %#x, features %#x, samples %#x, aligned to %u and %u, SIMD-groups of %u\n", link->device(), c.has, c.shaders, c.features,
	    c.samples, c.uniformAlign, c.storageAlign, c.lanes);
	const bool whole = vk::replay(file, *link, [&](const vk::Verdict &v) {
		scenes++;
		if (!v.refused.empty()) {
			refused++;
			printf("not drawn  %s: %s\n", v.scene.c_str(), v.refused.c_str());
		} else if (v.lanes != 0) {
			others++;
			printf("drawn      %s: for SIMD-groups of %u to compare, and these are of %u\n", v.scene.c_str(), v.lanes, c.lanes);
		} else if (v.far != 0) {
			/* (where an edge falls and how a filter rounds is a GPU's own affair, up to a point) */
			const bool few = v.far * 100 <= v.words;
			(few ? near : wrong)++;
			printf("%s %s: %" PRIu64 " words of %" PRIu64 " are others, the first %s\n", few ? "nearly    " : "WRONG     ", v.scene.c_str(),
			    v.far, v.words, v.first.c_str());
		} else {
			same++;
		}
		fflush(stdout);
	}, &why);
	if (!whole) {
		printf("%s\n", why.c_str());
	}
	printf("%u scenes: %u the same, %u nearly, %u wrong, %u not drawn, %u not compared\n", scenes, same, near, wrong, refused, others);
	return whole && scenes != 0 && wrong == 0 && refused == 0 ? 0 : 1;
}
