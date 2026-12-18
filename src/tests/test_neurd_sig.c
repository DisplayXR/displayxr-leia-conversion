// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Tests of the NeurD signature check and policy (leia_neurd_sig.h).
 *
 * The policy runs everywhere. The Linux manifest check runs on every POSIX
 * lane against throwaway keys derived here from fixed seeds (never Leia's):
 * a valid file, a modified file, an unlisted file, an edited manifest, another
 * key, a missing / short / long signature, symlinks, a group- or
 * world-writable directory and a wrong owner. RFC 8032 vectors pin the
 * algorithm to pure Ed25519, the one `openssl pkeyutl -sign -rawin` produces.
 *
 * On macOS, the Apple code-signature check (leia_sig_check_mac) against
 * files every Mac has: an Apple platform binary and this ad-hoc-signed test
 * (both refused: not Leia's team), a plain file (unsigned); and, when the
 * NeurD runtime package is installed, its libNeurD.dylib (OK) and a modified
 * copy (refused).
 *
 *   test_neurd_sig                         the tests
 *   test_neurd_sig verify <file> <key-hex> one check, for the OpenSSL interop
 *                                          test (tests/neurd_sig_openssl.sh);
 *                                          prints the status, exit 0 when OK
 *   test_neurd_sig verify-mac <file>       macOS: one code-signature check
 */

#include "leia_neurd_sig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;

#define CHECK(cond)                                                                                            \
	do {                                                                                                   \
		if (!(cond)) {                                                                                 \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
			g_fail++;                                                                              \
		}                                                                                              \
	} while (0)

/*
 *
 * Policy.
 *
 */

static void
test_parse_mode(void)
{
	enum leia_sig_mode m = LEIA_SIG_MODE_AUDIT;
	CHECK(leia_sig_parse_mode("auto", &m) && m == LEIA_SIG_MODE_AUTO);
	CHECK(leia_sig_parse_mode("ENFORCE", &m) && m == LEIA_SIG_MODE_ENFORCE);
	CHECK(leia_sig_parse_mode("Audit", &m) && m == LEIA_SIG_MODE_AUDIT);
	m = LEIA_SIG_MODE_ENFORCE;
	CHECK(!leia_sig_parse_mode("off", &m) && m == LEIA_SIG_MODE_ENFORCE); // there is no "off"
	CHECK(!leia_sig_parse_mode("", &m));
	CHECK(!leia_sig_parse_mode("auditx", &m));
	CHECK(!leia_sig_parse_mode(NULL, &m));
	CHECK(strcmp(leia_sig_mode_str(LEIA_SIG_MODE_AUDIT), "audit") == 0);
}

static void
test_policy(void)
{
	const uint64_t min = LEIA_SIG_VERSION(0, 5, 3);
	const uint64_t old = LEIA_SIG_VERSION(0, 5, 1);
	const uint64_t same = LEIA_SIG_VERSION(0, 5, 3);
	const uint64_t newer = LEIA_SIG_VERSION(0, 6, 0);
	const char *why = NULL;

	// Explicit modes win over everything.
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUDIT, false, true, true, newer, min, &why) == LEIA_SIG_POLICY_AUDIT);
	CHECK(why != NULL && strstr(why, "audit") != NULL);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUDIT, true, false, false, 0, 0, &why) == LEIA_SIG_POLICY_AUDIT);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_ENFORCE, false, false, true, old, 0, &why) == LEIA_SIG_POLICY_ENFORCE);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_ENFORCE, false, false, true, old, min, &why) == LEIA_SIG_POLICY_ENFORCE);

	// Windows, auto: always enforced, whatever the version claims.
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, true, false, false, 0, 0, &why) == LEIA_SIG_POLICY_ENFORCE);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, true, false, true, old, min, &why) == LEIA_SIG_POLICY_ENFORCE);

	// Linux, auto. A manifest (either file) means enforce, minimum set or not.
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, true, false, 0, 0, &why) == LEIA_SIG_POLICY_ENFORCE);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, true, true, old, min, &why) == LEIA_SIG_POLICY_ENFORCE);

	// Minimum unset (today): unsigned is audited, whatever its version.
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, true, newer, 0, &why) == LEIA_SIG_POLICY_AUDIT);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, false, 0, 0, &why) == LEIA_SIG_POLICY_AUDIT);
	CHECK(why != NULL && strstr(why, "no signed release") != NULL);

	// Minimum set: unsigned and older (trusted version) is audited...
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, true, old, min, &why) == LEIA_SIG_POLICY_AUDIT);
	// ...but deleting SIGNATURES from a release at or above the minimum does not downgrade it,
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, true, same, min, &why) == LEIA_SIG_POLICY_ENFORCE);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, true, newer, min, &why) == LEIA_SIG_POLICY_ENFORCE);
	// ...and a version claimed outside a root-owned directory cannot lower the bar.
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, false, old, min, &why) == LEIA_SIG_POLICY_ENFORCE);
	CHECK(why != NULL && strstr(why, "cannot be trusted") != NULL);
	CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, false, 0, min, NULL) == LEIA_SIG_POLICY_ENFORCE);

	// The shipped minimum: 0.5.2, NeurD's first release signed on Linux. An unsigned 0.5.1 (the
	// released Linux packages, with a root-owned VERSION.txt) still loads after a WARN; an
	// unsigned 0.5.2 or later is refused.
	{
		const uint64_t shipped = (uint64_t)LEIA_NEURD_MIN_SIGNED_VERSION_LINUX;
		CHECK(shipped == LEIA_SIG_VERSION(0, 5, 2));
		CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, true, LEIA_SIG_VERSION(0, 5, 1), shipped, &why) ==
		      LEIA_SIG_POLICY_AUDIT);
		CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, true, LEIA_SIG_VERSION(0, 4, 6), shipped, &why) ==
		      LEIA_SIG_POLICY_AUDIT);
		CHECK(leia_sig_decide(LEIA_SIG_MODE_AUTO, false, false, true, LEIA_SIG_VERSION(0, 5, 2), shipped, &why) ==
		      LEIA_SIG_POLICY_ENFORCE);
	}

	// Admission.
	CHECK(leia_sig_admit(LEIA_SIG_POLICY_ENFORCE, LEIA_SIG_OK));
	CHECK(!leia_sig_admit(LEIA_SIG_POLICY_ENFORCE, LEIA_SIG_UNSIGNED));
	CHECK(!leia_sig_admit(LEIA_SIG_POLICY_ENFORCE, LEIA_SIG_UNSAFE_LOCATION));
	CHECK(!leia_sig_admit(LEIA_SIG_POLICY_ENFORCE, LEIA_SIG_MODIFIED));
	CHECK(leia_sig_admit(LEIA_SIG_POLICY_AUDIT, LEIA_SIG_MODIFIED));
	CHECK(leia_sig_admit(LEIA_SIG_POLICY_AUDIT, LEIA_SIG_UNSIGNED));

	// The shipped constant: unset until a signed NeurD release exists (see the header).
	CHECK(LEIA_SIG_VERSION(0, 5, 3) > LEIA_SIG_VERSION(0, 5, 2));
	CHECK(LEIA_SIG_VERSION(1, 0, 0) > LEIA_SIG_VERSION(0, 65535, 65535));
	for (int s = LEIA_SIG_OK; s <= LEIA_SIG_IO_ERROR; s++) {
		CHECK(strcmp(leia_sig_status_str((enum leia_sig_status)s), "unknown") != 0);
	}
}

#ifndef _WIN32

#include "monocypher-ed25519.h"

#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 *
 * The Linux manifest check.
 *
 */

static char g_root[PATH_MAX];

struct key
{
	uint8_t sk[64];
	uint8_t pk[32];
};

static void
make_key(struct key *k, uint8_t fill)
{
	uint8_t seed[32];
	memset(seed, fill, sizeof(seed));
	crypto_ed25519_key_pair(k->sk, k->pk, seed);
}

static void
path_join(char *out, size_t cap, const char *a, const char *b)
{
	snprintf(out, cap, "%s/%s", a, b);
}

static void
write_file(const char *path, const void *data, size_t n)
{
	FILE *f = fopen(path, "wb");
	CHECK(f != NULL);
	if (f != NULL) {
		CHECK(fwrite(data, 1, n, f) == n);
		fclose(f);
	}
}

static size_t
read_file(const char *path, void *data, size_t cap)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return 0;
	}
	const size_t n = fread(data, 1, cap, f);
	fclose(f);
	return n;
}

static void
hex512(const uint8_t *data, size_t n, char out[129])
{
	uint8_t h[64];
	crypto_sha512(h, data, n);
	for (int i = 0; i < 64; i++) {
		snprintf(out + 2 * i, 3, "%02x", h[i]);
	}
}

//! A fake library: deterministic bytes.
static void
make_lib(const char *path, uint8_t salt, uint8_t *bytes, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		bytes[i] = (uint8_t)(i * 31u + salt);
	}
	write_file(path, bytes, n);
}

//! Writes SIGNATURES (the given lines) and SIGNATURES.sig (signed by @p k) into @p dir.
static void
sign_dir(const char *dir, const char *manifest, const struct key *k)
{
	char p[PATH_MAX + 128];
	path_join(p, sizeof(p), dir, LEIA_SIG_MANIFEST);
	write_file(p, manifest, strlen(manifest));
	uint8_t sig[64];
	crypto_ed25519_sign(sig, k->sk, (const uint8_t *)manifest, strlen(manifest));
	path_join(p, sizeof(p), dir, LEIA_SIG_MANIFEST_SIG);
	write_file(p, sig, sizeof(sig));
}

static void
mkdir_ok(const char *p, mode_t mode)
{
	CHECK(mkdir(p, mode) == 0 || errno == EEXIST);
	CHECK(chmod(p, mode) == 0);
}

static enum leia_sig_status
check(const char *path, const uint8_t (*keys)[32], size_t n, struct leia_sig_report *r)
{
	leia_sig_check_posix(path, keys, n, (uint32_t)getuid(), g_root, r);
	return leia_sig_report_status(r);
}

static void
test_rfc8032(void)
{
	// RFC 8032 §7.1 TEST 1 (empty message) and TEST 2 (one byte): pure Ed25519.
	static const uint8_t pk1[32] = {0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7, 0xd5, 0x4b, 0xfe,
	                                0xd3, 0xc9, 0x64, 0x07, 0x3a, 0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6,
	                                0x23, 0x25, 0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a};
	static const uint8_t sig1[64] = {
	    0xe5, 0x56, 0x43, 0x00, 0xc3, 0x60, 0xac, 0x72, 0x90, 0x86, 0xe2, 0xcc, 0x80, 0x6e, 0x82, 0x8a,
	    0x84, 0x87, 0x7f, 0x1e, 0xb8, 0xe5, 0xd9, 0x74, 0xd8, 0x73, 0xe0, 0x65, 0x22, 0x49, 0x01, 0x55,
	    0x5f, 0xb8, 0x82, 0x15, 0x90, 0xa3, 0x3b, 0xac, 0xc6, 0x1e, 0x39, 0x70, 0x1c, 0xf9, 0xb4, 0x6b,
	    0xd2, 0x5b, 0xf5, 0xf0, 0x59, 0x5b, 0xbe, 0x24, 0x65, 0x51, 0x41, 0x43, 0x8e, 0x7a, 0x10, 0x0b};
	static const uint8_t pk2[32] = {0x3d, 0x40, 0x17, 0xc3, 0xe8, 0x43, 0x89, 0x5a, 0x92, 0xb7, 0x0a,
	                                0xa7, 0x4d, 0x1b, 0x7e, 0xbc, 0x9c, 0x98, 0x2c, 0xcf, 0x2e, 0xc4,
	                                0x96, 0x8c, 0xc0, 0xcd, 0x55, 0xf1, 0x2a, 0xf4, 0x66, 0x0c};
	static const uint8_t msg2[1] = {0x72};
	static const uint8_t sig2[64] = {
	    0x92, 0xa0, 0x09, 0xa9, 0xf0, 0xd4, 0xca, 0xb8, 0x72, 0x0e, 0x82, 0x0b, 0x5f, 0x64, 0x25, 0x40,
	    0xa2, 0xb2, 0x7b, 0x54, 0x16, 0x50, 0x3f, 0x8f, 0xb3, 0x76, 0x22, 0x23, 0xeb, 0xdb, 0x69, 0xda,
	    0x08, 0x5a, 0xc1, 0xe4, 0x3e, 0x15, 0x99, 0x6e, 0x45, 0x8f, 0x36, 0x13, 0xd0, 0xf1, 0x1d, 0x8c,
	    0x38, 0x7b, 0x2e, 0xae, 0xb4, 0x30, 0x2a, 0xee, 0xb0, 0x0d, 0x29, 0x16, 0x12, 0xbb, 0x0c, 0x00};
	CHECK(crypto_ed25519_check(sig1, pk1, NULL, 0) == 0);
	CHECK(crypto_ed25519_check(sig2, pk2, msg2, 1) == 0);
	CHECK(crypto_ed25519_check(sig2, pk1, msg2, 1) != 0);
	CHECK(crypto_ed25519_check(sig1, pk1, msg2, 1) != 0);
}

static void
test_manifest(void)
{
	struct key ka, kb;
	make_key(&ka, 0x11);
	make_key(&kb, 0x22);
	uint8_t keys_a_[1][32];
	uint8_t keys_ab[2][32];
	uint8_t keys_b[1][32];
	memcpy(keys_a_[0], ka.pk, 32);
	const uint8_t(*keys_a)[32] = (const uint8_t(*)[32])keys_a_;
	memcpy(keys_ab[0], kb.pk, 32);
	memcpy(keys_ab[1], ka.pk, 32);
	memcpy(keys_b[0], kb.pk, 32);

	char rt[PATH_MAX + 64], lib[PATH_MAX + 128], other[PATH_MAX + 128], p[PATH_MAX + 128];
	path_join(rt, sizeof(rt), g_root, "rt");
	mkdir_ok(rt, 0755);
	path_join(lib, sizeof(lib), rt, "libNeurD.so");
	path_join(other, sizeof(other), rt, "libOther.so");
	uint8_t bytes[4096], obytes[512];
	make_lib(lib, 7, bytes, sizeof(bytes));
	make_lib(other, 9, obytes, sizeof(obytes));

	char h[129], manifest[1024];
	hex512(bytes, sizeof(bytes), h);
	// A decoy line first: a name that merely ends or starts with the real one must not match.
	char hdecoy[129];
	hex512(obytes, sizeof(obytes), hdecoy);
	snprintf(manifest, sizeof(manifest), "%s  xlibNeurD.so\n%s  libNeurD.so.bak\n%s  libNeurD.so\n", hdecoy, hdecoy,
	         h);
	sign_dir(rt, manifest, &ka);

	struct leia_sig_report r;

	// Valid.
	CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
	CHECK(r.has_manifest && r.location_ok && r.signature == LEIA_SIG_OK);
	CHECK(strstr(r.resolved, "/rt/libNeurD.so") != NULL);
	// Rotation: any listed key will do.
	CHECK(check(lib, (const uint8_t(*)[32])keys_ab, 2, &r) == LEIA_SIG_OK);
	// Another key only.
	CHECK(check(lib, (const uint8_t(*)[32])keys_b, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
	// The production keys never accept a throwaway signature.
	CHECK(check(lib, kLeiaNeurdPublicKeys, kLeiaNeurdPublicKeyCount, &r) == LEIA_SIG_BAD_SIGNATURE);
	CHECK(kLeiaNeurdPublicKeyCount >= 1);

	// Unlisted file in the same, validly signed directory.
	CHECK(check(other, keys_a, 1, &r) == LEIA_SIG_NOT_LISTED);
	CHECK(r.has_manifest);

	// Modified after signing.
	bytes[100] ^= 1;
	write_file(lib, bytes, sizeof(bytes));
	CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_MODIFIED);
	bytes[100] ^= 1;
	write_file(lib, bytes, sizeof(bytes));
	CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
	// Appended bytes.
	{
		uint8_t longer[4097];
		memcpy(longer, bytes, sizeof(bytes));
		longer[4096] = 0;
		write_file(lib, longer, sizeof(longer));
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_MODIFIED);
		write_file(lib, bytes, sizeof(bytes));
	}

	// Edited manifest (the modified file's hash written in), signature unchanged.
	{
		char edited[2048];
		snprintf(edited, sizeof(edited), "%s", manifest);
		char *line = strstr(edited, "  libNeurD.so\n") - 128;
		line[0] = line[0] == 'a' ? 'b' : 'a';
		path_join(p, sizeof(p), rt, LEIA_SIG_MANIFEST);
		write_file(p, edited, strlen(edited));
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
		// A line appended to the manifest is an edit too.
		snprintf(edited, sizeof(edited), "%s%s  libEvil.so\n", manifest, h);
		write_file(p, edited, strlen(edited));
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
		write_file(p, manifest, strlen(manifest));
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
	}

	// The signature: missing, short, long, empty, then a missing manifest.
	{
		char sp[PATH_MAX + 128];
		path_join(sp, sizeof(sp), rt, LEIA_SIG_MANIFEST_SIG);
		uint8_t sig[65];
		CHECK(read_file(sp, sig, sizeof(sig)) == 64);
		CHECK(unlink(sp) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
		CHECK(r.has_manifest); // a lone manifest is not "unsigned": auto enforces it
		write_file(sp, sig, 63);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
		sig[64] = 0;
		write_file(sp, sig, 65);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
		write_file(sp, sig, 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
		write_file(sp, sig, 64);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);

		// Several signatures (one per signing key, during a key rotation): any one by a listed
		// key will do, in any position; the others may be by a key this build does not know.
		{
			uint8_t multi[(LEIA_SIG_MAX_SIGNATURES + 1) * 64];
			uint8_t sb[64];
			crypto_ed25519_sign(sb, kb.sk, (const uint8_t *)manifest, strlen(manifest));
			memcpy(multi, sb, 64);
			memcpy(multi + 64, sig, 64);
			write_file(sp, multi, 128); // unknown key first, then ours
			CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
			CHECK(check(lib, (const uint8_t(*)[32])keys_b, 1, &r) == LEIA_SIG_OK);
			memcpy(multi, sig, 64);
			memcpy(multi + 64, sb, 64);
			write_file(sp, multi, 128); // ours first
			CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
			// Neither signature by a listed key.
			struct key kc;
			make_key(&kc, 0x33);
			uint8_t keys_c[1][32];
			memcpy(keys_c[0], kc.pk, 32);
			CHECK(check(lib, (const uint8_t(*)[32])keys_c, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
			// Not a whole number of signatures.
			write_file(sp, multi, 127);
			CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
			// The most there may be: ours last.
			for (unsigned n = 0; n + 1 < LEIA_SIG_MAX_SIGNATURES; n++) {
				memcpy(multi + 64 * n, sb, 64);
			}
			memcpy(multi + 64 * (LEIA_SIG_MAX_SIGNATURES - 1), sig, 64);
			write_file(sp, multi, 64 * LEIA_SIG_MAX_SIGNATURES);
			CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
			// One more is not Leia's.
			memcpy(multi + 64 * (LEIA_SIG_MAX_SIGNATURES - 1), sb, 64);
			memcpy(multi + 64 * LEIA_SIG_MAX_SIGNATURES, sig, 64);
			write_file(sp, multi, sizeof(multi));
			CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
			write_file(sp, sig, 64);
			CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
		}

		path_join(p, sizeof(p), rt, LEIA_SIG_MANIFEST);
		CHECK(unlink(p) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_BAD_SIGNATURE);
		CHECK(r.has_manifest); // a lone signature neither
		CHECK(unlink(sp) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_UNSIGNED);
		CHECK(!r.has_manifest);
		sign_dir(rt, manifest, &ka);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
	}

	// Symlinks: the file checked is the file loaded (the target), against ITS manifest.
	{
		char links[PATH_MAX + 64], evil[PATH_MAX + 64], ln[PATH_MAX + 128], elib[PATH_MAX + 128];
		path_join(links, sizeof(links), g_root, "links");
		mkdir_ok(links, 0755);
		path_join(ln, sizeof(ln), links, "libNeurD.so");
		unlink(ln);
		CHECK(symlink(lib, ln) == 0);
		CHECK(check(ln, keys_a, 1, &r) == LEIA_SIG_OK);
		CHECK(strcmp(r.resolved, ln) != 0 && strstr(r.resolved, "/rt/libNeurD.so") != NULL);

		// A link in the signed directory to an unsigned file elsewhere is that file.
		path_join(evil, sizeof(evil), g_root, "evil");
		mkdir_ok(evil, 0755);
		path_join(elib, sizeof(elib), evil, "libNeurD.so");
		write_file(elib, bytes, sizeof(bytes)); // the same bytes, but no manifest next to it
		char rln[PATH_MAX + 128];
		path_join(rln, sizeof(rln), rt, "libLinked.so");
		unlink(rln);
		CHECK(symlink(elib, rln) == 0);
		CHECK(check(rln, keys_a, 1, &r) == LEIA_SIG_UNSIGNED);
		CHECK(strstr(r.resolved, "/evil/libNeurD.so") != NULL);
		// A symlinked directory component resolves too.
		char dl[PATH_MAX + 64], via[PATH_MAX + 128];
		path_join(dl, sizeof(dl), g_root, "dirlink");
		unlink(dl);
		CHECK(symlink(rt, dl) == 0);
		path_join(via, sizeof(via), dl, "libNeurD.so");
		CHECK(check(via, keys_a, 1, &r) == LEIA_SIG_OK);
		CHECK(strstr(r.resolved, "/rt/libNeurD.so") != NULL);
		// A missing file.
		path_join(via, sizeof(via), rt, "libMissing.so");
		CHECK(check(via, keys_a, 1, &r) == LEIA_SIG_IO_ERROR);
	}

	// The location: group- / world-writable directory, a writable file, the wrong owner.
	{
		CHECK(chmod(rt, 0777) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_UNSAFE_LOCATION);
		CHECK(r.signature == LEIA_SIG_OK && !r.location_ok && strstr(r.location_why, "writable") != NULL);
		CHECK(chmod(rt, 0775) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_UNSAFE_LOCATION);
		CHECK(chmod(rt, 0755) == 0);
		CHECK(chmod(lib, 0666) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_UNSAFE_LOCATION);
		CHECK(chmod(lib, 0644) == 0);
		// A parent above the library's directory.
		CHECK(chmod(g_root, 0777) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_UNSAFE_LOCATION);
		CHECK(chmod(g_root, 0700) == 0);
		CHECK(check(lib, keys_a, 1, &r) == LEIA_SIG_OK);
		// Owned by someone else than the required owner (production: root).
		leia_sig_check_posix(lib, keys_a, 1, (uint32_t)getuid() + 1u, g_root, &r);
		CHECK(leia_sig_report_status(&r) == LEIA_SIG_UNSAFE_LOCATION && strstr(r.location_why, "owned by") != NULL);
		// Production rule: owned by root up to "/". The test tree is the user's.
		if (getuid() != 0) {
			leia_sig_check_posix(lib, keys_a, 1, 0u, NULL, &r);
			CHECK(leia_sig_report_status(&r) == LEIA_SIG_UNSAFE_LOCATION);
		}
		char why[192];
		CHECK(!leia_sig_location_ok("relative/path", 0, NULL, why, sizeof(why)));
	}
}

static void
rm_tree(const char *dir)
{
	char cmd[2 * PATH_MAX + 64];
	snprintf(cmd, sizeof(cmd), "chmod -R u+rwx '%s' 2>/dev/null; rm -rf '%s'", dir, dir);
	if (system(cmd) != 0) {
		fprintf(stderr, "note: could not remove %s\n", dir);
	}
}

static int
hexval(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

//! `verify <file> <64-hex key>`: the location is not checked (the interop test's tree is the user's).
static int
verify_cli(const char *file, const char *key_hex)
{
	uint8_t key[1][32];
	if (strlen(key_hex) != 64) {
		fprintf(stderr, "key: 64 hex digits\n");
		return 2;
	}
	for (int i = 0; i < 32; i++) {
		const int a = hexval(key_hex[2 * i]), b = hexval(key_hex[2 * i + 1]);
		if (a < 0 || b < 0) {
			fprintf(stderr, "key: not hex\n");
			return 2;
		}
		key[0][i] = (uint8_t)(a * 16 + b);
	}
	struct leia_sig_report r;
	leia_sig_check_posix(file, (const uint8_t(*)[32])key, 1, (uint32_t)getuid(), NULL, &r);
	printf("%s\n", r.signature == LEIA_SIG_OK ? "OK" : leia_sig_status_str(r.signature));
	return r.signature == LEIA_SIG_OK ? 0 : 1;
}

#endif // !_WIN32

#ifdef __APPLE__

/*
 *
 * macOS: Apple code signing.
 *
 */

static const char kNeurdMacLib[] = "/Library/Application Support/Immersity/NeurD-Runtime/libNeurD.dylib";

static void
test_mac(const char *self)
{
	char signer[64];
	int32_t os = 0;

	CHECK(leia_sig_check_mac(NULL, LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os) == LEIA_SIG_IO_ERROR);
	CHECK(leia_sig_check_mac("/bin/ls", NULL, signer, sizeof(signer), &os) == LEIA_SIG_IO_ERROR);

	// An Apple platform binary: validly signed, not by Leia's team.
	CHECK(leia_sig_check_mac("/bin/ls", LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os) ==
	      LEIA_SIG_OTHER_SIGNER);

	// This test, ad-hoc signed by the linker (arm64) or unsigned (x86_64): never OK.
	char real[PATH_MAX];
	if (realpath(self, real) != NULL) {
		const enum leia_sig_status st = leia_sig_check_mac(real, LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os);
		CHECK(st == LEIA_SIG_OTHER_SIGNER || st == LEIA_SIG_UNSIGNED);
		CHECK(!leia_sig_admit(LEIA_SIG_POLICY_ENFORCE, st));
	}

	// Not code at all.
	char plain[PATH_MAX + 32];
	path_join(plain, sizeof(plain), g_root, "plain.dylib");
	write_file(plain, "not a library\n", 14);
	CHECK(leia_sig_check_mac(plain, LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os) == LEIA_SIG_UNSIGNED);
	CHECK(signer[0] == '\0');

	// The installed NeurD runtime, when this Mac has it (CI does not): Leia's, and a
	// one-byte edit of a copy is caught.
	if (access(kNeurdMacLib, R_OK) != 0) {
		printf("SKIP macOS NeurD runtime not installed (%s)\n", kNeurdMacLib);
		return;
	}
	CHECK(leia_sig_check_mac(kNeurdMacLib, LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os) == LEIA_SIG_OK);
	CHECK(strcmp(signer, LEIA_NEURD_MAC_TEAM_ID) == 0);
	CHECK(leia_sig_check_mac(kNeurdMacLib, "AAAAAAAAAA", signer, sizeof(signer), &os) == LEIA_SIG_OTHER_SIGNER);

	FILE *in = fopen(kNeurdMacLib, "rb");
	CHECK(in != NULL);
	if (in == NULL) {
		return;
	}
	fseek(in, 0, SEEK_END);
	const long n = ftell(in);
	fseek(in, 0, SEEK_SET);
	uint8_t *bytes = n > 0 ? (uint8_t *)malloc((size_t)n) : NULL;
	const bool got = bytes != NULL && fread(bytes, 1, (size_t)n, in) == (size_t)n;
	fclose(in);
	CHECK(got);
	if (got) {
		char copy[PATH_MAX + 32];
		path_join(copy, sizeof(copy), g_root, "libNeurD.dylib");
		write_file(copy, bytes, (size_t)n);
		// The unmodified copy still verifies (the location rule is the caller's).
		CHECK(leia_sig_check_mac(copy, LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os) == LEIA_SIG_OK);
		bytes[n / 2] ^= 0x01; // a byte of code / data, covered by a page hash
		write_file(copy, bytes, (size_t)n);
		const enum leia_sig_status st = leia_sig_check_mac(copy, LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os);
		CHECK(st != LEIA_SIG_OK);
		printf("macOS: modified copy -> %s (OSStatus %d)\n", leia_sig_status_str(st), (int)os);
	}
	free(bytes);
}

static int
verify_mac_cli(const char *file)
{
	char signer[64];
	int32_t os = 0;
	const enum leia_sig_status st = leia_sig_check_mac(file, LEIA_NEURD_MAC_TEAM_ID, signer, sizeof(signer), &os);
	printf("%s (team '%s', OSStatus %d)\n", st == LEIA_SIG_OK ? "OK" : leia_sig_status_str(st), signer, (int)os);
	return st == LEIA_SIG_OK ? 0 : 1;
}

#endif // __APPLE__

int
main(int argc, char **argv)
{
#ifndef _WIN32
	if (argc == 4 && strcmp(argv[1], "verify") == 0) {
		return verify_cli(argv[2], argv[3]);
	}
#endif
#ifdef __APPLE__
	if (argc == 3 && strcmp(argv[1], "verify-mac") == 0) {
		return verify_mac_cli(argv[2]);
	}
#endif
#ifdef _WIN32
	(void)argc;
	(void)argv;
#endif
	test_parse_mode();
	test_policy();
#ifndef _WIN32
	test_rfc8032();
	const char *base = getenv("TMPDIR");
	snprintf(g_root, sizeof(g_root), "%s/neurd_sig_XXXXXX", base != NULL && base[0] != '\0' ? base : "/tmp");
	if (mkdtemp(g_root) == NULL) {
		fprintf(stderr, "FAIL mkdtemp\n");
		return 1;
	}
	// realpath: the reports carry resolved paths (macOS: /var -> /private/var).
	// PATH_MAX bytes: glibc's _FORTIFY_SOURCE aborts on a smaller buffer.
	char real_root[PATH_MAX];
	if (realpath(g_root, real_root) != NULL) {
		snprintf(g_root, sizeof(g_root), "%s", real_root);
	}
	CHECK(chmod(g_root, 0700) == 0);
	test_manifest();
#ifdef __APPLE__
	test_mac(argv[0]);
#endif
	rm_tree(g_root);
#endif
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("PASS test_neurd_sig\n");
	return 0;
}
