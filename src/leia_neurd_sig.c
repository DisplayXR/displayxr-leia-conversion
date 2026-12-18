// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The NeurD signature policy (every OS) and the Linux manifest check.
 *         See leia_neurd_sig.h.
 */

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // realpath, O_CLOEXEC
#endif

#include "leia_neurd_sig.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/*
 *
 * Policy (every OS).
 *
 */

static bool
ieq(const char *a, const char *b)
{
	for (; *a != '\0' && *b != '\0'; a++, b++) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
			return false;
		}
	}
	return *a == *b;
}

bool
leia_sig_parse_mode(const char *s, enum leia_sig_mode *out)
{
	if (s == NULL) {
		return false;
	}
	if (ieq(s, "auto")) {
		*out = LEIA_SIG_MODE_AUTO;
	} else if (ieq(s, "enforce")) {
		*out = LEIA_SIG_MODE_ENFORCE;
	} else if (ieq(s, "audit")) {
		*out = LEIA_SIG_MODE_AUDIT;
	} else {
		return false;
	}
	return true;
}

const char *
leia_sig_mode_str(enum leia_sig_mode mode)
{
	switch (mode) {
	case LEIA_SIG_MODE_AUTO: return "auto";
	case LEIA_SIG_MODE_ENFORCE: return "enforce";
	case LEIA_SIG_MODE_AUDIT: return "audit";
	default: return "?";
	}
}

const char *
leia_sig_status_str(enum leia_sig_status status)
{
	switch (status) {
	case LEIA_SIG_OK: return "signed by Leia";
	case LEIA_SIG_UNSIGNED: return "not signed (no " LEIA_SIG_MANIFEST " / signature)";
	case LEIA_SIG_BAD_SIGNATURE:
		return "its " LEIA_SIG_MANIFEST " is not signed by Leia (edited, signed with another key, or one of "
		       LEIA_SIG_MANIFEST " / " LEIA_SIG_MANIFEST_SIG " is missing or malformed)";
	case LEIA_SIG_NOT_LISTED: return "not listed in its " LEIA_SIG_MANIFEST;
	case LEIA_SIG_MODIFIED: return "modified after signing (hash differs from " LEIA_SIG_MANIFEST ")";
	case LEIA_SIG_OTHER_SIGNER: return "signed, but not by Leia's certificate";
	case LEIA_SIG_UNSAFE_LOCATION:
		return "not in a root-owned directory (the file and every parent must be owned by root and not group- or "
		       "world-writable)";
	case LEIA_SIG_IO_ERROR: return "could not be read";
	default: return "unknown";
	}
}

enum leia_sig_policy
leia_sig_decide(enum leia_sig_mode mode,
                bool windows,
                bool has_manifest,
                bool version_trusted,
                uint64_t version,
                uint64_t min_signed_version,
                const char **why)
{
	const char *dummy = NULL;
	if (why == NULL) {
		why = &dummy;
	}
	if (mode == LEIA_SIG_MODE_AUDIT) {
		*why = "SignatureCheck=audit (development)";
		return LEIA_SIG_POLICY_AUDIT;
	}
	if (mode == LEIA_SIG_MODE_ENFORCE) {
		*why = "SignatureCheck=enforce";
		return LEIA_SIG_POLICY_ENFORCE;
	}
	if (windows) {
		*why = "every Windows release of the Leia conversion runtime is signed";
		return LEIA_SIG_POLICY_ENFORCE;
	}
	if (has_manifest) {
		// Either file present: removing just the signature, or just the
		// manifest, is tampering, not an unsigned release.
		*why = "it carries a signature manifest";
		return LEIA_SIG_POLICY_ENFORCE;
	}
	if (min_signed_version == 0) {
		*why = "unsigned, and no signed release is known yet (LEIA_NEURD_MIN_SIGNED_VERSION_LINUX unset)";
		return LEIA_SIG_POLICY_AUDIT;
	}
	if (!version_trusted) {
		// A version claimed in a directory anyone could have written to cannot
		// lower the bar.
		*why = "its version cannot be trusted (no root-owned VERSION.txt) and signed releases exist";
		return LEIA_SIG_POLICY_ENFORCE;
	}
	if (version >= min_signed_version) {
		*why = "its version is at or above the first signed release";
		return LEIA_SIG_POLICY_ENFORCE;
	}
	*why = "unsigned release older than the first signed one";
	return LEIA_SIG_POLICY_AUDIT;
}

enum leia_sig_policy
leia_sig_decide_macos(enum leia_sig_mode mode, bool has_manifest, bool location_ok, const char **why)
{
	const char *dummy = NULL;
	if (why == NULL) {
		why = &dummy;
	}
	if (mode == LEIA_SIG_MODE_AUDIT) {
		*why = "SignatureCheck=audit (development)";
		return LEIA_SIG_POLICY_AUDIT;
	}
	if (mode == LEIA_SIG_MODE_ENFORCE) {
		*why = "SignatureCheck=enforce";
		return LEIA_SIG_POLICY_ENFORCE;
	}
	if (has_manifest) {
		*why = "it carries a signature manifest";
		return LEIA_SIG_POLICY_ENFORCE;
	}
	if (location_ok) {
		// Only root can have put it there: the .pkg's install directory.
		*why = "no signed macOS release exists yet, and it sits in a root-only location";
		return LEIA_SIG_POLICY_AUDIT;
	}
	*why = "unsigned, and not in a root-only location (no signed macOS release exists yet, so only the "
	       "installed package's directory is trusted)";
	return LEIA_SIG_POLICY_ENFORCE;
}

#ifndef _WIN32

/*
 *
 * Linux (POSIX) manifest check. Ed25519 + SHA-512 from Monocypher
 * (third_party/monocypher, RFC 8032 Ed25519: crypto_ed25519_check, which is
 * what `openssl pkeyutl -sign -rawin` produces; crypto_eddsa_check would be
 * the BLAKE2b variant).
 *
 */

#include "monocypher-ed25519.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

/*!
 * Leia's NeurD Linux signing keys, raw 32-byte Ed25519 public keys. A manifest
 * signed by any of them is accepted. Rotation: add the new key here in a
 * provider release before NeurD switches to it, drop the old one later. Public
 * keys only; no private key belongs in this repository. To compute one:
 *   openssl pkey -in key.pem -pubout -outform DER | tail -c 32 | xxd -i
 */
const uint8_t kLeiaNeurdPublicKeys[][32] = {
    // NeurD Linux signing key 1 (the key NeurD's own Linux check accepts)
    {0x33, 0x7d, 0x12, 0x86, 0x96, 0x09, 0xd4, 0xd1, 0xa4, 0x2b, 0x8d, 0xc5, 0x62, 0xb0, 0xc7, 0x38,
     0x47, 0xb1, 0xb4, 0x87, 0x6b, 0xdd, 0x32, 0xfe, 0xfe, 0xf4, 0x59, 0xa0, 0xef, 0xd2, 0xde, 0x93},
};
const size_t kLeiaNeurdPublicKeyCount = sizeof(kLeiaNeurdPublicKeys) / sizeof(kLeiaNeurdPublicKeys[0]);

#define SHA512_SIZE 64u

bool
leia_sig_location_ok(const char *resolved_path, uint32_t trusted_uid, const char *stop_dir, char *why, size_t why_cap)
{
	if (why != NULL && why_cap > 0) {
		why[0] = '\0';
	}
	if (resolved_path == NULL || resolved_path[0] != '/') {
		if (why != NULL) {
			snprintf(why, why_cap, "not an absolute resolved path");
		}
		return false;
	}
	const char *stop = (stop_dir != NULL && stop_dir[0] != '\0') ? stop_dir : "/";
	char cur[PATH_MAX];
	if (snprintf(cur, sizeof(cur), "%s", resolved_path) >= (int)sizeof(cur)) {
		if (why != NULL) {
			snprintf(why, why_cap, "path too long");
		}
		return false;
	}
	for (;;) {
		struct stat st;
		// lstat: a resolved path has no links left; one appearing now is a swap.
		if (lstat(cur, &st) != 0) {
			if (why != NULL) {
				snprintf(why, why_cap, "cannot stat %s", cur);
			}
			return false;
		}
		if (S_ISLNK(st.st_mode)) {
			if (why != NULL) {
				snprintf(why, why_cap, "%s is a symlink", cur);
			}
			return false;
		}
		if ((uint32_t)st.st_uid != trusted_uid) {
			if (why != NULL) {
				snprintf(why, why_cap, "%s is owned by uid %lu, not %lu", cur, (unsigned long)st.st_uid,
				         (unsigned long)trusted_uid);
			}
			return false;
		}
		if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
			if (why != NULL) {
				snprintf(why, why_cap, "%s is group- or world-writable", cur);
			}
			return false;
		}
		if (strcmp(cur, stop) == 0 || strcmp(cur, "/") == 0) {
			return true;
		}
		char *slash = strrchr(cur, '/');
		if (slash == NULL) {
			return false;
		}
		if (slash == cur) {
			cur[1] = '\0'; // the parent is the root
		} else {
			*slash = '\0';
		}
	}
}

//! Reads at most @p max bytes of @p name in @p dirfd; NULL when absent, empty or larger.
//! @p exists says whether the file exists at all.
static unsigned char *
read_small_at(int dirfd, const char *name, size_t max, size_t *size, bool *exists)
{
	*size = 0;
	*exists = false;
	const int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		*exists = errno != ENOENT;
		return NULL;
	}
	*exists = true;
	unsigned char *data = (unsigned char *)malloc(max + 1);
	size_t got = 0;
	while (data != NULL && got < max + 1) {
		const ssize_t n = read(fd, data + got, max + 1 - got);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			break;
		}
		got += (size_t)n;
	}
	close(fd);
	if (data != NULL && (got == 0 || got > max)) {
		free(data);
		return NULL;
	}
	*size = got;
	return data;
}

//! SHA-512 of an open file, lowercase hex.
static bool
sha512_hex_fd(int fd, char hex[2 * SHA512_SIZE + 1])
{
	unsigned char buf[64 * 1024];
	uint8_t digest[SHA512_SIZE];
	crypto_sha512_ctx ctx;
	crypto_sha512_init(&ctx);
	for (;;) {
		const ssize_t n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0) {
			return false;
		}
		if (n == 0) {
			break;
		}
		crypto_sha512_update(&ctx, buf, (size_t)n);
	}
	crypto_sha512_final(&ctx, digest);
	static const char kHex[] = "0123456789abcdef";
	for (size_t i = 0; i < SHA512_SIZE; i++) {
		hex[2 * i] = kHex[digest[i] >> 4];
		hex[2 * i + 1] = kHex[digest[i] & 0xf];
	}
	hex[2 * SHA512_SIZE] = '\0';
	return true;
}

//! The hex hash the manifest lists for exactly @p name ("<128 hex>  <name>" lines), or NULL.
static const char *
find_hash(const char *manifest, size_t size, const char *name)
{
	const size_t name_len = strlen(name);
	const char *line = manifest;
	const char *end = manifest + size;
	while (line < end) {
		const char *eol = (const char *)memchr(line, '\n', (size_t)(end - line));
		const size_t len = (size_t)((eol != NULL ? eol : end) - line);
		if (len == 2 * SHA512_SIZE + 2 + name_len && line[2 * SHA512_SIZE] == ' ' &&
		    line[2 * SHA512_SIZE + 1] == ' ' && memcmp(line + 2 * SHA512_SIZE + 2, name, name_len) == 0) {
			return line;
		}
		line += len + 1;
	}
	return NULL;
}

void
leia_sig_check_posix(const char *path,
                     const uint8_t (*keys)[32],
                     size_t key_count,
                     uint32_t trusted_uid,
                     const char *stop_dir,
                     struct leia_sig_report *out)
{
	memset(out, 0, sizeof(*out));
	out->signature = LEIA_SIG_IO_ERROR;
	snprintf(out->location_why, sizeof(out->location_why), "not checked");

	// The file itself, not a link to it: its manifest is the one next to it,
	// and this is the path the caller loads.
	char resolved[PATH_MAX];
	if (path == NULL || realpath(path, resolved) == NULL) {
		snprintf(out->location_why, sizeof(out->location_why), "cannot resolve the path");
		return;
	}
	snprintf(out->resolved, sizeof(out->resolved), "%s", resolved);
	char *slash = strrchr(resolved, '/'); // realpath's result is absolute
	const char *name = slash + 1;
	char dir[PATH_MAX];
	if (slash == resolved) {
		snprintf(dir, sizeof(dir), "/");
	} else {
		snprintf(dir, sizeof(dir), "%.*s", (int)(slash - resolved), resolved);
	}

	out->location_ok = leia_sig_location_ok(resolved, trusted_uid, stop_dir, out->location_why,
	                                        sizeof(out->location_why));

	const int dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dirfd < 0) {
		return;
	}
	// O_NOFOLLOW: the name was resolved above; a link appearing now is a swap.
	const int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	struct stat fst, pst;
	if (fd < 0 || fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
		if (fd >= 0) {
			close(fd);
		}
		close(dirfd);
		return;
	}
	// The file hashed below is the one the location check looked at.
	if (lstat(resolved, &pst) != 0 || pst.st_dev != fst.st_dev || pst.st_ino != fst.st_ino) {
		out->location_ok = false;
		snprintf(out->location_why, sizeof(out->location_why), "%.160s changed while it was checked", resolved);
	}

	size_t manifest_size = 0, sig_size = 0;
	bool manifest_exists = false, sig_exists = false;
	unsigned char *manifest =
	    read_small_at(dirfd, LEIA_SIG_MANIFEST, LEIA_SIG_MAX_MANIFEST, &manifest_size, &manifest_exists);
	unsigned char *sig =
	    read_small_at(dirfd, LEIA_SIG_MANIFEST_SIG, LEIA_SIG_MAX_SIGNATURES * LEIA_SIG_ED25519_SIG_SIZE, &sig_size,
	                  &sig_exists);
	close(dirfd);
	out->has_manifest = manifest_exists || sig_exists;

	if (!out->has_manifest) {
		out->signature = LEIA_SIG_UNSIGNED;
	} else if (manifest == NULL || sig == NULL || sig_size == 0 || sig_size % LEIA_SIG_ED25519_SIG_SIZE != 0) {
		out->signature = LEIA_SIG_BAD_SIGNATURE;
	} else {
		// One signature per signing key: any one by a listed key will do. The others may be by
		// a key this build does not know yet, during a rotation (LeiaInc/media_sdk#667).
		bool signed_by_key = false;
		for (size_t off = 0; off < sig_size && !signed_by_key; off += LEIA_SIG_ED25519_SIG_SIZE) {
			for (size_t i = 0; i < key_count && !signed_by_key; i++) {
				signed_by_key = crypto_ed25519_check(sig + off, keys[i], manifest, manifest_size) == 0;
			}
		}
		if (!signed_by_key) {
			out->signature = LEIA_SIG_BAD_SIGNATURE;
		} else {
			// Signed by a listed key: the manifest's content is trusted from here on.
			const char *listed = find_hash((const char *)manifest, manifest_size, name);
			char hex[2 * SHA512_SIZE + 1];
			if (listed == NULL) {
				out->signature = LEIA_SIG_NOT_LISTED;
			} else if (!sha512_hex_fd(fd, hex)) {
				out->signature = LEIA_SIG_IO_ERROR;
			} else {
				out->signature =
				    memcmp(listed, hex, 2 * SHA512_SIZE) == 0 ? LEIA_SIG_OK : LEIA_SIG_MODIFIED;
			}
		}
	}
	free(manifest);
	free(sig);
	close(fd);
}

enum leia_sig_status
leia_sig_report_status(const struct leia_sig_report *r)
{
	if (r->signature != LEIA_SIG_OK) {
		return r->signature;
	}
	return r->location_ok ? LEIA_SIG_OK : LEIA_SIG_UNSAFE_LOCATION;
}

#endif // !_WIN32
