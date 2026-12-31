#!/usr/bin/env python3
"""HackiOS AuthStore static dependency builder (mbedcrypto 3.6.2 + apple-auth v0.1.3).

Maintained by hacki-oss-distributions for HackiOS XNU / GSI builds.
Compiles without cmake directly with the configured iOS cross-compiler.
"""
import argparse
import concurrent.futures
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

MBEDCRYPTO_SOURCES = [
    'aes.c', 'aesni.c', 'aesce.c', 'aria.c', 'asn1parse.c', 'asn1write.c',
    'base64.c', 'bignum.c', 'bignum_core.c', 'bignum_mod.c', 'bignum_mod_raw.c',
    'block_cipher.c', 'camellia.c', 'ccm.c', 'chacha20.c', 'chachapoly.c',
    'cipher.c', 'cipher_wrap.c', 'constant_time.c', 'cmac.c', 'ctr_drbg.c',
    'des.c', 'dhm.c', 'ecdh.c', 'ecdsa.c', 'ecjpake.c', 'ecp.c',
    'ecp_curves.c', 'ecp_curves_new.c', 'entropy.c', 'entropy_poll.c',
    'error.c', 'gcm.c', 'hkdf.c', 'hmac_drbg.c', 'lmots.c', 'lms.c',
    'md.c', 'md5.c', 'memory_buffer_alloc.c', 'nist_kw.c', 'oid.c',
    'padlock.c', 'pem.c', 'pk.c', 'pk_ecc.c', 'pk_wrap.c', 'pkcs12.c',
    'pkcs5.c', 'pkparse.c', 'pkwrite.c', 'platform.c', 'platform_util.c',
    'poly1305.c', 'psa_crypto.c', 'psa_crypto_aead.c', 'psa_crypto_cipher.c',
    'psa_crypto_client.c', 'psa_crypto_driver_wrappers_no_static.c',
    'psa_crypto_ecp.c', 'psa_crypto_ffdh.c', 'psa_crypto_hash.c',
    'psa_crypto_mac.c', 'psa_crypto_pake.c', 'psa_crypto_rsa.c',
    'psa_crypto_se.c', 'psa_crypto_slot_management.c',
    'psa_crypto_storage.c', 'psa_its_file.c', 'psa_util.c', 'ripemd160.c',
    'rsa.c', 'rsa_alt_helpers.c', 'sha1.c', 'sha256.c', 'sha512.c', 'sha3.c',
    'threading.c', 'timing.c', 'version.c', 'version_features.c',
]

APPLE_AUTH_SOURCES = [
    'src/adi/core.cpp',
    'src/adi/key_derivation.cpp',
    'src/adi/file_key/mutation.cpp',
    'src/adi/state.cpp',
    'src/adi/otp.cpp',
    'src/adi/mac.cpp',
    'src/adi/android.cpp',
    'src/adi/parameters.cpp',
    'src/adi/provisioning.cpp',
    'src/adi/provisioning/mixer.cpp',
    'src/adi/provisioning/seed.cpp',
    'src/crypto/crypto.cpp',
    'src/store/core.cpp',
]

STATIC_EXPORT_H = """#ifndef APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT
#define APPLE_AUTH_NO_EXPORT
#define APPLE_AUTH_DEPRECATED
#define APPLE_AUTH_DEPRECATED_EXPORT
#define APPLE_AUTH_DEPRECATED_NO_EXPORT
#endif
"""


def compile_batch(jobs, max_workers):
    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
        futs = [pool.submit(subprocess.run, cmd, check=True) for cmd in jobs]
        for fut in concurrent.futures.as_completed(futs):
            fut.result()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--deps-src', required=True, type=Path, help='Directory containing mbedtls-3.6.2 and apple-auth')
    ap.add_argument('--out', required=True, type=Path, help='Output directory for lib/ and include/')
    ap.add_argument('--cc', default='xnu-clang')
    ap.add_argument('--cxx', default='xnu-clang++')
    ap.add_argument('--libtool', default='libtool')
    ap.add_argument('--sdk', required=True)
    ap.add_argument('--arch-flags', default='-arch arm64e -mios-version-min=16.0')
    ap.add_argument('--patch', default=Path(__file__).with_name('apple_auth_store_md.patch'), type=Path)
    args = ap.parse_args()

    out_lib = args.out / 'lib'
    out_inc = args.out / 'include'
    stamp = args.out / '.built.stamp'
    arch_list = shlex.split(args.arch_flags)
    stamp_val = f'{args.cc}|{args.arch_flags}|{args.sdk}\n'
    if (out_lib / 'libmbedcrypto.a').is_file() and (out_lib / 'libapple_auth_adi.a').is_file() \
            and stamp.is_file() and stamp.read_text() == stamp_val:
        print(f'build_deps: cached in {args.out}')
        return

    mbed_src = args.deps_src / 'mbedtls-3.6.2'
    auth_src = args.deps_src / 'apple-auth'
    if not mbed_src.is_dir():
        raise SystemExit(f'Missing mbedtls source tree: {mbed_src}')
    if not auth_src.is_dir():
        raise SystemExit(f'Missing apple-auth source tree: {auth_src}')

    work = args.out / 'obj'
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)
    out_lib.mkdir(parents=True, exist_ok=True)

    # Copy/stage apple-auth source so downloads/ tree stays pristine before patching.
    aa_stage = work / 'apple-auth-src'
    shutil.copytree(auth_src, aa_stage, symlinks=True, ignore=shutil.ignore_patterns('.git'))
    subprocess.run(['patch', '-d', str(aa_stage), '-p1', '-i', str(args.patch)], check=True)

    gen_inc = work / 'gen-inc'
    (gen_inc / 'apple_auth').mkdir(parents=True, exist_ok=True)
    (gen_inc / 'apple_auth' / 'export.h').write_text(STATIC_EXPORT_H, encoding='utf-8')

    workers = min(16, os.cpu_count() or 4)
    common_flags = [*arch_list, '-isysroot', args.sdk, '-Os', '-g0', '-fstack-protector-strong']

    # 1. Build libmbedcrypto.a
    mbed_obj = work / 'mbed'
    mbed_obj.mkdir(parents=True, exist_ok=True)
    mbed_jobs = []
    mbed_objs = []
    mbed_lib_dir = mbed_src / 'library'
    mbed_inc_dir = mbed_src / 'include'
    for rel in MBEDCRYPTO_SOURCES:
        obj = mbed_obj / (rel + '.o')
        mbed_objs.append(obj)
        mbed_jobs.append([
            args.cc, *common_flags,
            f'-I{mbed_inc_dir}', f'-I{mbed_lib_dir}',
            '-c', str(mbed_lib_dir / rel), '-o', str(obj),
        ])
    compile_batch(mbed_jobs, workers)
    subprocess.run([args.libtool, '-static', '-o', str(out_lib / 'libmbedcrypto.a'), *[str(o) for o in mbed_objs]], check=True)

    # 2. Build libapple_auth_adi.a
    aa_obj = work / 'aa'
    aa_obj.mkdir(parents=True, exist_ok=True)
    aa_jobs = []
    aa_objs = []
    for rel in APPLE_AUTH_SOURCES:
        obj = aa_obj / (rel.replace('/', '_') + '.o')
        aa_objs.append(obj)
        aa_jobs.append([
            args.cxx, *common_flags, '-std=c++20', '-DAPPLE_AUTH_STATIC_DEFINE',
            f'-I{aa_stage / "include"}', f'-I{gen_inc}',
            f'-I{aa_stage / "src"}', f'-I{mbed_inc_dir}',
            '-c', str(aa_stage / rel), '-o', str(obj),
        ])
    compile_batch(aa_jobs, workers)
    subprocess.run([args.libtool, '-static', '-o', str(out_lib / 'libapple_auth_adi.a'), *[str(o) for o in aa_objs]], check=True)

    # 3. Install headers
    if out_inc.exists():
        shutil.rmtree(out_inc)
    shutil.copytree(mbed_inc_dir, out_inc)
    shutil.copytree(aa_stage / 'include' / 'apple_auth', out_inc / 'apple_auth')
    shutil.copy2(gen_inc / 'apple_auth' / 'export.h', out_inc / 'apple_auth' / 'export.h')

    shutil.rmtree(work)
    stamp.write_text(stamp_val, encoding='utf-8')
    print(f'build_deps: built libmbedcrypto.a + libapple_auth_adi.a in {args.out}')


if __name__ == '__main__':
    main()
