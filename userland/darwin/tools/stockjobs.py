#!/usr/bin/env python3
"""The job list of a system whose /sbin/launchd is Apple's and is process 1 from the start: Apple's own, from the job cache
of the IPSW, with as little changed as a phone without Apple's hardware needs.

usage: stockjobs.py [--console] [--env LABEL NAME=VALUE]... [--job NAME.plist]... ROOTFS OUT.plist

launchd takes its jobs from /System/Library/xpc/launchd.plist, which the system image of mkimage26.py --ram has as a link
to OUT in the port's own volume (/darwin/xpc/launchd.plist): the list can change without the system's gigabytes being made
and sent again. Every job of Apple's is in it with all it says of itself, when it starts and what keeps it alive among that;
the changes are CHANGES and LEFT_OUT below, each with its reason, and are printed.

  --console          a job that says nothing of its standard output and error has them on the console, the only log there is
  --env LABEL NAME=VALUE  a job of Apple's with one more variable (CA_PRINT_DETACHING=1 of com.apple.backboardd: why a layer is
                     not the display's to blend)
  --job NAME.plist   a job of the port's own beside them
"""
import os
import plistlib
import sys

CACHE = 'System/Library/xpc/launchd.plist'
DAEMONS = '/System/Library/LaunchDaemons/'
CONSOLE = '/dev/console'

# Not in the list, by label. A service nobody offers is refused at once, where one whose daemon never answers is waited for.
LEFT_OUT = {
    'com.apple.watchdogd': 'no watchdog of Apple\'s to feed, and launchd panics when it ends again and again',
    'com.apple.driverkitd': 'the kernel loads no driver from outside itself, and panics at a request of it (OSKext::iokitDaemonAvailable)',
    'com.apple.PerfPowerServices': 'the kernel refuses to run it (a core busy from boot to the end of every run)',
    'com.apple.ScreenTimeAgent': 'a core busy all the time',
    'com.apple.syncdefaultsd': 'ended 32 times in four minutes',
    'com.apple.osanalytics.osanalyticshelper': 'ended 39 times in four minutes',
}


def without_conclave(job):
    """launchd imports no job that names a conclave unless it trusts the list it comes from, and nothing here is signed"""
    return job.pop('_Conclave', None) is not None


def without_device_tree(job):
    """wifid waits for a node "wlan" of the device tree, which only the kernel's network driver stands for here"""
    return job.pop('_LimitLoadToDeviceTree', None) is not None


def without_secure_indicator(job):
    """the camera's and microphone's indicator is drawn by exclave hardware: QuartzCore's own switch leaves it out"""
    job.setdefault('EnvironmentVariables', {})['CA_DISABLE_SECURE_INDICATOR'] = '1'
    return True


# (labels, or None for every job; what is done to it)
CHANGES = (
    (None, without_conclave),
    (('com.apple.wifid',), without_device_tree),
    (('com.apple.backboardd', 'com.apple.SpringBoard'), without_secure_indicator),
)


def label_of(path, job):
    return job.get('Label') or os.path.basename(path)[:-len('.plist')]


def stock_jobs(jobs, console=False, env=()):
    """JOBS (path: job) as a phone here gets them, and a line of text for each job that is not Apple's to the letter."""
    out, said = {}, []
    for path, job in jobs.items():
        label = label_of(path, job)
        if label in LEFT_OUT:
            said.append(f'{label}: left out, {LEFT_OUT[label]}')
            continue
        job = dict(job)
        if 'EnvironmentVariables' in job:
            job['EnvironmentVariables'] = dict(job['EnvironmentVariables'])
        done = [change.__name__ for labels, change in CHANGES if (labels is None or label in labels) and change(job)]
        if done:
            said.append(f'{label}: {", ".join(done).replace("_", " ")}')
        for of, name, value in env:
            if of == label:
                job.setdefault('EnvironmentVariables', {})[name] = value
                said.append(f'{label}: {name}={value}')
        if console:
            for key in ('StandardOutPath', 'StandardErrorPath'):
                job.setdefault(key, CONSOLE)
        out[path] = job
    return out, said


def main():
    args, console, ours, env = [], False, [], []
    given = iter(sys.argv[1:])
    for a in given:
        if a == '--console':
            console = True
        elif a == '--env':
            label, (name, is_, value) = next(given, ''), next(given, '').partition('=')
            if not label or not name or not is_:
                sys.exit(__doc__)
            env.append((label, name, value))
        elif a == '--job':
            ours.append(next(given, None))
        elif a.startswith('-'):
            sys.exit(__doc__)
        else:
            args.append(a)
    if len(args) != 2 or None in ours:
        sys.exit(__doc__)
    with open(os.path.join(args[0], CACHE), 'rb') as f:
        cache = plistlib.load(f)
    apple = len(cache['LaunchDaemons'])
    cache['LaunchDaemons'], said = stock_jobs(cache['LaunchDaemons'], console, env)
    kept = len(cache['LaunchDaemons'])
    for path in ours:
        with open(path, 'rb') as f:
            cache['LaunchDaemons'][DAEMONS + os.path.basename(path)] = plistlib.load(f)
    with open(args[1], 'wb') as f:
        plistlib.dump(cache, f, fmt=plistlib.FMT_BINARY)
    for line in said:
        print('  ' + line)
    print(f'stockjobs: {kept} of Apple\'s {apple} jobs, {len(ours)} of the port\'s own')


if __name__ == '__main__':
    main()
