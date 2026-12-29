/*
 * Darwin: what stands between the two sides of the station boundary
 * (sys/board/sta.h).
 *
 * Whoever wants a network asks from wherever it happens to be: an ioctl of wifid's, the thread
 * that brings the radio up. The station side wants to be called by one thread, one call at a
 * time, and a scan or a join takes seconds. So what is asked for is noted here and done by a
 * thread of this file's; the asker returns at once and hears the outcome as an event. One
 * request of each kind can wait: a second scan asked for while the first has not begun
 * replaces it, as does a second join.
 *
 * What the last scan heard is kept here, so that it can be read without entering the station
 * side, and so is the list of channels -- and what every scan has heard of late (the beacon cache).
 *
 * The network the kernel was given in a file is a standing request: joined at the start, and
 * again whenever the radio is turned back on (Settings' switch), until somebody asks for
 * another network -- as Darwin itself rejoins the networks it knows. If that other network cannot
 * be joined (a wrong passphrase), the standing one is joined again. And when the access point sends
 * the station away (a router restarting, or dropping a station it thinks idle: deauthentication),
 * the standing network is joined again after a moment, then less and less often while that fails:
 * wifid does not, since it never joined that network itself. So too when the standing network could
 * not be joined at all -- at the start, or when the radio came back on: an access point that still
 * holds the station of a run that ended without leaving it can authenticate it and then let three
 * association requests go unanswered while it lets the old one go (29.11: no network for the whole
 * run, and nobody tried again; the next boot, the same access point answered at once).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/board/sta.h>
#include <sys/systm.h>

#include "wifi.h"
#include "kernel.h"

#define HEARD_MOST      128
#define CHANNELS_MOST   96

static LCK_GRP_DECLARE(sta_lock_group, "darwin-sta");
static LCK_MTX_DECLARE(sta_lock, &sta_lock_group);

static const struct darwin_sta_ops *sta_ops;   /* the station side, while there is one */
static bool sta_thread_made;
static bool sta_calls;                          /* the thread is in a call of the station side's */
static unsigned sta_reads;                      /* ... and so many others are in its state() */
static bool sta_on;                             /* the radio's power, as last asked for */

/* what has been asked for and not begun */
static bool asked_power, asked_power_on, asked_scan, asked_join, asked_leave;
static struct darwin_sta_scan asked_scan_what;
static struct darwin_sta_join asked_join_what;
static bool asked_join_by_darwin;               /* ... asked for with darwin_sta_ask_join(), not by this file itself */
static struct darwin_sta_join standing;        /* the network joined whenever the radio comes on (ssid_length 0: none) */
static struct darwin_sta_join fallback;        /* ... as it was before a join that has not come through yet */
static uint64_t rejoin_at;                      /* when the standing network is joined again after it was lost (0: not) */
static unsigned rejoin_tries;                   /* ... and how many times that has been tried since it was last joined */
static bool rejoining;                          /* the join under way is such a one */
static bool join_by_darwin;                     /* the join under way, or the last, was asked_join_by_darwin (the thread's) */
/*
 * A network joined is asked of every QUALITY_MS how it is heard (ops->quality()), and Apple80211 told when that changes:
 * wifid draws the status bar's bars from the signal it is told of last, and was told it once, at the join -- and the
 * radio's firmware keeps the joined access point's beacons to itself, so the signal of the join was the only one there was.
 */
#define QUALITY_MS      2000
static bool sta_joined;                         /* a network is joined, as far as this thread knows */
/*
 * The country Darwin's locale settled on (wifid's COUNTRY_CODE: from the access points' beacons, the cell network, where
 * the phone is), and the radio asked to keep to it where the station side can be asked (ops->country). wifid sets it
 * every few seconds until it is taken, and again whenever its locale is looked at: the radio is asked only on a change.
 */
static char darwin_country[2];
static bool asked_country;
static char asked_country_code[2];
static uint64_t quality_at;                     /* when it is asked next (0: not) */

static struct darwin_sta_bss *heard;           /* by the last scan that came to an end */
static unsigned heard_count;
/*
 * What every scan has heard of late: the beacon cache that Apple80211's BEACON_SCAN_CACHE_REQ (390) reads, which is
 * how Settings fills its list of networks before (and whether or not) its own scans end. One scan's list replaces the
 * last, and a scan covers only the channels it was asked for -- Settings asks for 2.4 GHz, then 5 GHz -- so the cache
 * merges them: an access point is replaced by its latest hearing and kept CACHE_KEEP_MS after it. (Who reads it says
 * how old is too old: wifid serves a scan from it only out of the last 30 s.) Emptied when the radio goes off.
 */
#define CACHE_MOST      128
#define CACHE_KEEP_MS   (5 * 60 * 1000)
static struct darwin_sta_bss *cache;
static uint64_t cache_heard_ms[CACHE_MOST];     /* when each was heard, in ms of uptime */
static unsigned cache_count;
static uint64_t cache_merged_ms;                /* when a scan last ended into it (0: never) */
static bool asked_refresh;                      /* a scan for the cache alone (darwin_sta_cache_refresh): Darwin not told */
static bool scan_running;                       /* the thread is in a scan, Darwin's or the cache's */
static struct darwin_sta_channel channels[CHANNELS_MOST];
static unsigned channel_count;

static void
heard_one(const struct darwin_sta_bss *bss, __unused void *context)
{
	/* (only the thread writes the list, and it reads the count without the lock) */
	if (heard_count < HEARD_MOST) {
		lck_mtx_lock(&sta_lock);
		heard[heard_count++] = *bss;
		lck_mtx_unlock(&sta_lock);
	}
}

static uint64_t
uptime_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* An access point heard `at` (ms of uptime) into the beacon cache (sta_lock held): its latest hearing is what stays */
static void
cache_put(const struct darwin_sta_bss *bss, uint64_t at)
{
	unsigned i;

	for (i = 0; i < cache_count && memcmp(cache[i].bssid, bss->bssid, sizeof(cache[i].bssid)) != 0; i++) {
	}
	if (i < cache_count && cache_heard_ms[i] > at) {
		return;                 /* (heard since, by a scan that kept it longer) */
	}
	if (i == cache_count && cache_count < CACHE_MOST) {
		cache_count++;
	} else if (i == cache_count) {
		i = 0;                  /* full: the one heard longest ago goes */
		for (unsigned j = 1; j < cache_count; j++) {
			i = cache_heard_ms[j] < cache_heard_ms[i] ? j : i;
		}
	}
	cache[i] = *bss;
	cache_heard_ms[i] = at;
}

/* What was heard too long ago, out of the beacon cache (sta_lock held) */
static void
cache_expire(uint64_t now)
{
	for (unsigned i = 0; i < cache_count;) {
		if (now - cache_heard_ms[i] > CACHE_KEEP_MS) {
			cache_count--;
			cache[i] = cache[cache_count];
			cache_heard_ms[i] = cache_heard_ms[cache_count];
		} else {
			i++;
		}
	}
}

/* What Darwin's scan that has just ended heard, into the beacon cache (the thread's, after ops->heard()) */
static void
cache_merge(void)
{
	uint64_t now = uptime_ms();

	lck_mtx_lock(&sta_lock);
	cache_expire(now);
	for (unsigned h = 0; h < heard_count; h++) {
		cache_put(&heard[h], now - (heard[h].age_ms < now ? heard[h].age_ms : now));
	}
	lck_mtx_unlock(&sta_lock);
}

/* One access point a scan for the cache alone heard (its ops->heard() callback): into the cache, not into `heard` */
static void
cache_one(const struct darwin_sta_bss *bss, __unused void *context)
{
	uint64_t now = uptime_ms();

	lck_mtx_lock(&sta_lock);
	cache_put(bss, now - (bss->age_ms < now ? bss->age_ms : now));
	lck_mtx_unlock(&sta_lock);
}

/* A scan of either kind is over (sta_lock held) */
static void
scan_ended(void)
{
	scan_running = false;
	cache_merged_ms = uptime_ms();
	asked_refresh = false;          /* (any scan has made it fresh) */
}

/*
 * The standing network to be joined again (sta_lock held): after 2 s, three times, then after 30 s, as long as it
 * is the standing one and nobody asks for anything else.
 */
static void
rejoin_later(void)
{
	uint64_t deadline;

	if (standing.ssid_length == 0 || !sta_on || asked_join || asked_leave) {
		return;
	}
	clock_interval_to_deadline(rejoin_tries < 3 ? 2000 : 30000, NSEC_PER_MSEC, &deadline);
	rejoin_tries++;
	rejoin_at = deadline;
}

/* A country's two capitals; not Apple's codes for several at once (X0, XZ ...), nor the world's "00": no radio keeps to those */
static bool
country_real(const char code[2])
{
	return code[0] >= 'A' && code[0] <= 'Z' && code[0] != 'X' && code[1] >= 'A' && code[1] <= 'Z';
}

static void
sta_runs(__unused void *parameter, __unused wait_result_t result)
{
	static struct darwin_sta_scan scan;
	static struct darwin_sta_join join;

	for (;;) {
		const struct darwin_sta_ops *ops;
		bool power = false, power_on = false, leave = false, do_join = false, do_rejoin = false, do_scan = false;
		bool do_refresh = false, do_country = false;
		char country[2] = { 0 };
		int error = 0;

		lck_mtx_lock(&sta_lock);
		while (sta_ops == NULL || !(asked_power || asked_leave || asked_join || asked_scan || asked_refresh || asked_country)) {
			if (rejoin_at != 0 && sta_ops != NULL && mach_absolute_time() >= rejoin_at) {
				rejoin_at = 0;
				if (standing.ssid_length != 0 && sta_on) {
					asked_join_what = standing;
					asked_join = rejoining = true;
					asked_join_by_darwin = false;
				}
				continue;
			}
			if (sta_joined && quality_at != 0 && sta_ops != NULL && sta_ops->quality != NULL &&
			    mach_absolute_time() >= quality_at) {
				break;
			}
			{
				/* (with no station, a rejoin's time come and gone would wake this at once, every time: not slept to) */
				uint64_t deadline = sta_ops != NULL ? rejoin_at : 0;

				if (sta_joined && quality_at != 0 && sta_ops != NULL && sta_ops->quality != NULL &&
				    (deadline == 0 || quality_at < deadline)) {
					deadline = quality_at;
				}
				if (deadline != 0) {
					lck_mtx_sleep_deadline(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT, deadline);
				} else {
					lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT);
				}
			}
		}
		if (!(asked_power || asked_leave || asked_join || asked_scan || asked_refresh || asked_country)) {
			/* nothing asked: the quality tick (the wait above ends so only with a station side that has quality()) */
			bool changed;

			ops = sta_ops;
			clock_interval_to_deadline(QUALITY_MS, NSEC_PER_MSEC, &quality_at);
			sta_calls = true;
			lck_mtx_unlock(&sta_lock);
			/*
			 * Passed on every time, changed or not: what of it wifid is told, and when, is Apple80211's business
			 * (bsd/dev/board/core/apple80211.c, LQM_MIN_MS) -- told only on a change, a signal that held still was told once,
			 * 2 s after the join, before wifid had set the link up to take it, and the bars stayed at none; told every
			 * 2 s, wifid fell behind and a scan's end waited behind the reports.
			 */
			changed = ops->quality();
			darwin_apple80211_event(DARWIN_STA_QUALITY, changed);
			lck_mtx_lock(&sta_lock);
			sta_calls = false;
			lck_mtx_unlock(&sta_lock);
			thread_wakeup((event_t)&sta_calls);
			continue;
		}
		ops = sta_ops;
		/* one thing at a time, in the order that makes sense when several wait */
		if (asked_power) {
			power = true;
			power_on = asked_power_on;
			asked_power = false;
		} else if (asked_country) {
			do_country = true;
			memcpy(country, asked_country_code, sizeof(country));
			asked_country = false;
		} else if (asked_leave) {
			leave = true;
			asked_leave = false;
		} else if (asked_join) {
			do_join = true;
			do_rejoin = rejoining;
			rejoining = false;
			join_by_darwin = asked_join_by_darwin;
			join = asked_join_what;
			bzero(&asked_join_what, sizeof(asked_join_what));
			asked_join = false;
		} else if (asked_scan) {
			do_scan = true;
			scan = asked_scan_what;
			asked_scan = false;
			scan_running = true;
		} else {
			do_refresh = true;
			asked_refresh = false;
			scan_running = true;
		}
		sta_calls = true;
		lck_mtx_unlock(&sta_lock);

		if (power) {
			struct darwin_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);
			bool was_joined = false;

			if (state != NULL) {
				ops->state(state);
				was_joined = state->phase == DARWIN_STA_JOINED;
				kfree_data(state, sizeof(*state));
			}
			error = ops->power(power_on);
			if (!power_on) {
				sta_joined = false;
			}
			if (!power_on && was_joined) {
				darwin_apple80211_event(DARWIN_STA_LINK, 0);
			}
			darwin_apple80211_event(DARWIN_STA_POWER, error == 0 ? power_on : !power_on);
			lck_mtx_lock(&sta_lock);
			if (error != 0 && !asked_power) {
				/*
				 * (sta_on was set when the power was asked for: the change did not happen, and what is said of the power --
				 * darwin_sta_powered(), the get-power request -- is to be what the radio is, as the event says it)
				 */
				sta_on = !power_on;
			}
			if (error == 0 && power_on && standing.ssid_length != 0 && !asked_join) {
				asked_join_what = standing;
				asked_join = true;
				asked_join_by_darwin = false;
			}
			lck_mtx_unlock(&sta_lock);
		} else if (do_country) {
			error = ops->country != NULL ? ops->country(country) : EOPNOTSUPP;
			printf("wifi: the radio is to keep to %c%c, the country Darwin's locale has: %d\n", country[0], country[1], error);
		} else if (leave) {
			sta_joined = false;
			ops->leave();
			darwin_apple80211_event(DARWIN_STA_LINK, 0);
		} else if (do_join) {
			uint8_t tried[sizeof(join.ssid)];
			uint8_t tried_length = join.ssid_length;
			bool tried_standing;

			memcpy(tried, join.ssid, sizeof(tried));
			error = ops->join(&join);
			bzero(&join, sizeof(join));
			sta_joined = error == 0;
			if (error == 0) {
				clock_interval_to_deadline(QUALITY_MS, NSEC_PER_MSEC, &quality_at);
			}
			darwin_apple80211_event(DARWIN_STA_JOIN_DONE, error);
			if (error == 0) {
				darwin_apple80211_event(DARWIN_STA_LINK, 1);
			}
			/* a join that did not come through (a wrong passphrase) leaves things as they were: the standing network again */
			lck_mtx_lock(&sta_lock);
			if (error != 0 && fallback.ssid_length != 0 && !asked_join && !asked_leave && !asked_power) {
				standing = asked_join_what = fallback;
				asked_join = true;
				asked_join_by_darwin = false;
			}
			bzero(&fallback, sizeof(fallback));
			/* (compared now, after the join: whoever asked for the standing one names it so once the join is asked) */
			tried_standing = standing.ssid_length != 0 && standing.ssid_length == tried_length &&
			    memcmp(standing.ssid, tried, tried_length) == 0;
			if (error == 0) {
				rejoin_tries = 0;
			} else if (do_rejoin || tried_standing) {
				rejoin_later();
			}
			lck_mtx_unlock(&sta_lock);
			if (error != 0 && tried_standing && !do_rejoin) {
				darwin_wifi_tell("wifi: the network of the file is not joined (%d): it is tried again in a moment\n", error);
			}
			if (do_rejoin && error == 0) {
				darwin_wifi_tell("wifi: THE NETWORK OF THE FILE IS JOINED AGAIN after it was lost\n");
			} else if (do_rejoin) {
				darwin_wifi_tell("wifi: the network of the file was lost and is not joined again yet (%d): it is tried "
				    "again later\n", error);
			}
		} else if (do_scan) {
			error = ops->scan(&scan);
			lck_mtx_lock(&sta_lock);
			heard_count = 0;
			lck_mtx_unlock(&sta_lock);
			ops->heard(heard_one, NULL);
			cache_merge();
			lck_mtx_lock(&sta_lock);
			scan_ended();
			lck_mtx_unlock(&sta_lock);
			darwin_apple80211_event(DARWIN_STA_SCAN_DONE, error);
		} else if (do_refresh) {
			/* every channel, the radio's own way; what was heard goes to the cache, `heard` stays Darwin's last scan's */
			static const struct darwin_sta_scan every;

			error = ops->scan(&every);
			if (error == 0) {
				lck_mtx_lock(&sta_lock);
				cache_expire(uptime_ms());
				lck_mtx_unlock(&sta_lock);
				ops->heard(cache_one, NULL);
			}
			lck_mtx_lock(&sta_lock);
			scan_ended();
			lck_mtx_unlock(&sta_lock);
		}

		lck_mtx_lock(&sta_lock);
		sta_calls = false;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
}

/* ---- the station side ---------------------------------------------------------------------------------- */

void
darwin_sta_attach(const struct darwin_sta_ops *ops)
{
	struct darwin_sta_channel given[CHANNELS_MOST];
	unsigned count;
	thread_t thread;

	if (ops == NULL) {
		lck_mtx_lock(&sta_lock);
		sta_ops = NULL;
		while (sta_calls || sta_reads != 0) {
			lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_calls, THREAD_UNINT);
		}
		/*
		 * What was asked for and not begun is forgotten only now that no call is under way: such a call, as it ends,
		 * asks for what comes after it (the standing network after a join that failed, its rejoin later, its join
		 * once the radio is on), and the next station is not to act on any of that. A rejoin of the station gone is
		 * not tried by the next either.
		 */
		asked_power = asked_scan = asked_join = asked_leave = asked_country = false;
		bzero(&asked_join_what, sizeof(asked_join_what));
		rejoin_at = 0;
		rejoining = false;
		/* (a join that was asked for and never begun did not come through: the standing network is as it was before it) */
		if (standing.ssid_length == 0) {
			standing = fallback;
		}
		bzero(&fallback, sizeof(fallback));
		heard_count = channel_count = cache_count = 0;
		asked_refresh = false;
		lck_mtx_unlock(&sta_lock);
		return;
	}
	if (heard == NULL) {
		heard = kalloc_data(HEARD_MOST * sizeof(*heard), Z_WAITOK | Z_ZERO);
	}
	if (cache == NULL) {
		cache = kalloc_data(CACHE_MOST * sizeof(*cache), Z_WAITOK | Z_ZERO);
	}
	if (heard == NULL || cache == NULL) {
		darwin_wifi_tell("wifi: no memory for what a scan hears: nobody can ask the radio for a network\n");
		return;
	}
	if (!sta_thread_made) {
		if (kernel_thread_start(sta_runs, NULL, &thread) != KERN_SUCCESS) {
			darwin_wifi_tell("wifi: no thread for the station: nobody can ask the radio for a network\n");
			return;
		}
		thread_set_thread_name(thread, "wifi-station");
		thread_deallocate(thread);
		sta_thread_made = true;
	}
	/* (filled aside, then put in place under the lock: an ioctl may be reading the list at any time) */
	count = ops->channels(given, CHANNELS_MOST);
	if (count > CHANNELS_MOST) {
		count = CHANNELS_MOST;          /* (the radio's driver is built elsewhere: what it says is held to the list's room) */
	}
	lck_mtx_lock(&sta_lock);
	memcpy(channels, given, count * sizeof(*channels));
	channel_count = count;
	sta_ops = ops;
	sta_on = true;
	/* (a radio that comes again is asked for the country Darwin has, as the last one was) */
	if (darwin_country[0] != 0 && ops->country != NULL && country_real(darwin_country)) {
		memcpy(asked_country_code, darwin_country, sizeof(asked_country_code));
		asked_country = true;
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	darwin_apple80211_event(DARWIN_STA_POWER, 1);
}

void
darwin_sta_lost(int error)
{
	darwin_apple80211_event(DARWIN_STA_LINK, error != 0 ? error : ECONNRESET);
	lck_mtx_lock(&sta_lock);
	sta_joined = false;
	if (sta_ops != NULL) {
		rejoin_later();
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
}

/* ---- who wants a network ------------------------------------------------------------------------------- */

bool
darwin_sta_present(void)
{
	return sta_ops != NULL;
}

bool
darwin_sta_powered(void)
{
	return sta_ops != NULL && sta_on;
}

bool
darwin_sta_busy(void)
{
	bool busy;

	lck_mtx_lock(&sta_lock);
	busy = sta_ops != NULL && (sta_calls || asked_power || asked_leave || asked_join || asked_scan);
	lck_mtx_unlock(&sta_lock);
	return busy;
}

int
darwin_sta_ask_power(bool on)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL) {
		lck_mtx_unlock(&sta_lock);
		return ENXIO;
	}
	sta_on = on;
	asked_power = true;
	asked_power_on = on;
	if (!on) {
		asked_scan = asked_join = asked_leave = false;
		rejoin_at = 0;
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
darwin_sta_ask_scan(const struct darwin_sta_scan *what)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		lck_mtx_unlock(&sta_lock);
		return sta_ops == NULL ? ENXIO : ENETDOWN;
	}
	asked_scan_what = *what;
	asked_scan = true;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

/* A join asked for (sta_lock held). */
static int
ask_join(const struct darwin_sta_join *what, bool by_darwin)
{
	if (sta_ops == NULL || !sta_on) {
		return sta_ops == NULL ? ENXIO : ENETDOWN;
	}
	if (standing.ssid_length != 0) {
		fallback = standing;
	}
	bzero(&standing, sizeof(standing));     /* (whoever asks for a network now has the say) */
	rejoin_at = 0;
	asked_join_what = *what;
	asked_join = true;
	asked_join_by_darwin = by_darwin;
	asked_leave = false;
	return 0;
}

int
darwin_sta_ask_join_standing(const struct darwin_sta_join *what)
{
	int error;

	/*
	 * (made the standing network in the same hold of the lock as its join is asked for: in between, the thread could
	 * take the join, fail it and put back the standing network it replaced -- and this would then make the network
	 * that failed the standing one)
	 */
	lck_mtx_lock(&sta_lock);
	if ((error = ask_join(what, false)) == 0) {
		standing = *what;
	}
	lck_mtx_unlock(&sta_lock);
	if (error == 0) {
		thread_wakeup((event_t)&sta_ops);
	}
	return error;
}

int
darwin_sta_ask_join(const struct darwin_sta_join *what)
{
	int error;

	lck_mtx_lock(&sta_lock);
	error = ask_join(what, true);
	lck_mtx_unlock(&sta_lock);
	if (error == 0) {
		thread_wakeup((event_t)&sta_ops);
	}
	return error;
}

bool
darwin_sta_join_by_darwin(void)
{
	return join_by_darwin;
}

int
darwin_sta_ask_leave(void)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL) {
		lck_mtx_unlock(&sta_lock);
		return ENXIO;
	}
	asked_leave = true;
	asked_join = false;
	rejoin_at = 0;
	bzero(&asked_join_what, sizeof(asked_join_what));
	bzero(&fallback, sizeof(fallback));
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

bool
darwin_sta_heard(unsigned index, struct darwin_sta_bss *bss)
{
	bool there;

	lck_mtx_lock(&sta_lock);
	if ((there = index < heard_count)) {
		*bss = heard[index];
	}
	lck_mtx_unlock(&sta_lock);
	return there;
}

void
darwin_sta_cache_refresh(unsigned fresh_ms)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops != NULL && sta_on && cache != NULL && (cache_merged_ms == 0 || uptime_ms() - cache_merged_ms >= fresh_ms) &&
	    !asked_scan && !scan_running && !asked_refresh) {
		asked_refresh = true;
		thread_wakeup((event_t)&sta_ops);
	}
	lck_mtx_unlock(&sta_lock);
}

bool
darwin_sta_cached(unsigned index, struct darwin_sta_bss *bss)
{
	uint64_t now = uptime_ms(), ago;
	bool there;

	lck_mtx_lock(&sta_lock);
	if ((there = index < cache_count)) {
		*bss = cache[index];
		ago = now > cache_heard_ms[index] ? now - cache_heard_ms[index] : 0;
		bss->age_ms = ago < UINT32_MAX ? (uint32_t)ago : UINT32_MAX;
	}
	lck_mtx_unlock(&sta_lock);
	return there;
}

unsigned
darwin_sta_heard_count(void)
{
	unsigned count;

	lck_mtx_lock(&sta_lock);
	count = heard_count;
	lck_mtx_unlock(&sta_lock);
	return count;
}

void
darwin_sta_state(struct darwin_sta_state *state)
{
	const struct darwin_sta_ops *ops;

	bzero(state, sizeof(*state));
	lck_mtx_lock(&sta_lock);
	if ((ops = sta_ops) != NULL) {
		sta_reads++;
	}
	lck_mtx_unlock(&sta_lock);
	if (ops != NULL) {
		ops->state(state);
		lck_mtx_lock(&sta_lock);
		sta_reads--;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
}

unsigned
darwin_sta_channels(struct darwin_sta_channel *out, unsigned most)
{
	unsigned count;

	lck_mtx_lock(&sta_lock);
	count = channel_count < most ? channel_count : most;
	memcpy(out, channels, count * sizeof(*out));
	lck_mtx_unlock(&sta_lock);
	return count;
}

/*
 * The country whose rules the radio keeps to: the one Darwin set, once it has (what it set is what it reads back, as from
 * a radio that took it); before that, the radio's as the station side says (two letters; "00", the world's, is no country).
 */
bool
darwin_sta_country(char code[3])
{
	struct darwin_sta_state *state;
	bool known = false;

	lck_mtx_lock(&sta_lock);
	if (darwin_country[0] != 0) {
		code[0] = darwin_country[0];
		code[1] = darwin_country[1];
		code[2] = 0;
		known = true;
	}
	lck_mtx_unlock(&sta_lock);
	if (known) {
		return true;
	}
	state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);
	if (state == NULL) {
		return false;
	}
	darwin_sta_state(state);
	if (state->country[0] >= 'A' && state->country[0] <= 'Z' && state->country[1] >= 'A' && state->country[1] <= 'Z') {
		code[0] = state->country[0];
		code[1] = state->country[1];
		code[2] = 0;
		known = true;
	}
	kfree_data(state, sizeof(*state));
	return known;
}

void
darwin_sta_ask_country(const char code[2])
{
	lck_mtx_lock(&sta_lock);
	if (memcmp(darwin_country, code, sizeof(darwin_country)) != 0) {
		memcpy(darwin_country, code, sizeof(darwin_country));
		if (sta_ops != NULL && sta_ops->country != NULL && country_real(code)) {
			memcpy(asked_country_code, code, sizeof(asked_country_code));
			asked_country = true;
		}
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
}

bool
darwin_sta_address(uint8_t *address)
{
	const struct darwin_sta_ops *ops = sta_ops;

	if (ops != NULL) {
		memcpy(address, ops->address, 6);
	}
	return ops != NULL;
}
