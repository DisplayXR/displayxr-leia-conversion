// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Verify that a Leia conversion runtime library (NeurD) is Leia's
 *         BEFORE the provider loads it, and decide what to do when it is not.
 *
 * Why the provider checks at all: NeurD verifies its own signature inside
 * NeurD_init, but a modified library can simply drop that check. The provider
 * is the one that maps the file, so it checks the exact file it is about to
 * map, before any of its code runs. Once the library itself is verified, its
 * own checks of its plug-ins are trustworthy again.
 *
 * Two verifiers, one per OS, and one policy shared by both:
 *
 *  - Linux (leia_sig_check_posix): a signed manifest next to the library.
 *    `SIGNATURES` lists one `<sha512-hex>  <file name>` line per signed file
 *    (as sha512sum writes it); `SIGNATURES.sig` holds 1 to 8 pure Ed25519
 *    (RFC 8032) signatures over the manifest, 64 bytes each, one per signing
 *    key (two while Leia rotates its key, LeiaInc/media_sdk#667). Any one of
 *    them by a key in kLeiaNeurdPublicKeys is accepted; the others may be by a
 *    key this build does not know. The library's SHA-512 is hashed from an open file
 *    descriptor. For the verdict to mean anything the directory must be one
 *    only root can write: the library, and every directory from it up to `/`,
 *    must be owned by root and not group- or world-writable. Otherwise a
 *    signed library copied into a user-writable directory would pass, and its
 *    unsigned neighbours (loaded through $ORIGIN) would come along unchecked.
 *  - macOS (leia_sig_check_mac): Apple code signing. The library must
 *    satisfy "anchor apple generic and certificate leaf[subject.OU] =
 *    LEIA_NEURD_MAC_TEAM_ID" (Leia's Developer ID), validated strictly and
 *    offline, and sit in a root-only directory (leia_sig_location_ok, as on
 *    Linux). The macOS package carries no SIGNATURES manifest.
 *  - Windows (leia_sig_check_win): Authenticode, verified offline with
 *    WinVerifyTrust through a handle the caller then loads from; the leaf's
 *    organisation must be "Leia, Inc." and an issuing CA's public key must be
 *    one of kLeiaIssuerPins.
 *
 * Policy (leia_sig_decide): ENFORCE refuses a library that fails, AUDIT loads
 * it after one WARN. The SignatureCheck setting picks auto (default), enforce
 * or audit (development). In auto:
 *  - Windows: always enforce. Every NeurD release for Windows since 0.4.0 is
 *    Authenticode-signed, and the provider refuses NeurD older than 0.4.6 by
 *    default anyway.
 *  - macOS: always enforce (the `windows` argument of leia_sig_decide: "every
 *    release is signed"). The first macOS NeurD release, 0.5.2, is signed and
 *    notarised.
 *  - Linux: enforce when the candidate carries a manifest (either file), or
 *    when its version is at or above LEIA_NEURD_MIN_SIGNED_VERSION_LINUX, or
 *    when that constant is set and the candidate's version cannot be trusted.
 *    Audit an unsigned candidate older than that (or every unsigned one if
 *    the constant were 0).
 *    The version is the install's VERSION.txt, trusted only when it and the
 *    library's directory pass the root-owned check: deleting SIGNATURES from a
 *    new install, or editing VERSION.txt in a user directory, cannot turn
 *    enforcement into audit.
 *
 * Plain C, no NeurD header: built and tested on every lane.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Packs a version for comparisons here (not NeurD's own packing).
#define LEIA_SIG_VERSION(major, minor, patch)                                                                  \
	(((uint64_t)(major) << 32) | ((uint64_t)((minor)&0xffffu) << 16) | (uint64_t)((patch)&0xffffu))

/*!
 * The first NeurD release whose Linux packages carry the SHA-512 signature
 * manifest (LeiaInc/media_sdk#666): 0.5.2. Its first build, v0.5.2-rc2-QA,
 * ships SIGNATURES + SIGNATURES.sig + VERSION.txt in all three Linux packages
 * (internal, licensed, leia), and each verifies against kLeiaNeurdPublicKeys.
 * From this version on an unsigned candidate is refused in auto mode. Older
 * releases (0.5.1 and before) carry a root-owned VERSION.txt and no manifest,
 * so they are still audited: one WARN, then loaded. The unsigned
 * v0.5.2-rc1-QA pre-release also reads 0.5.2 and is refused; it is replaced
 * by rc2. 0 would mean "no signed release known" (audit every unsigned one).
 */
#define LEIA_NEURD_MIN_SIGNED_VERSION_LINUX LEIA_SIG_VERSION(0, 5, 2)

//! Files next to the library on Linux.
#define LEIA_SIG_MANIFEST "SIGNATURES"
#define LEIA_SIG_MANIFEST_SIG "SIGNATURES.sig"
//! A manifest lists a few files: a larger one is not Leia's.
#define LEIA_SIG_MAX_MANIFEST (64u * 1024u)
#define LEIA_SIG_ED25519_SIG_SIZE 64u
//! SIGNATURES.sig holds at most this many signatures (NeurD's own MAX_SIGNATURES).
#define LEIA_SIG_MAX_SIGNATURES 8u

enum leia_sig_mode
{
	LEIA_SIG_MODE_AUTO = 0, //!< the policy above
	LEIA_SIG_MODE_ENFORCE,  //!< refuse anything not verified, whatever its version
	LEIA_SIG_MODE_AUDIT,    //!< development: verify, WARN, load anyway
};

enum leia_sig_status
{
	LEIA_SIG_OK = 0,           //!< signed by Leia and unmodified
	LEIA_SIG_UNSIGNED,         //!< no manifest and no signature next to it / no Authenticode signature
	LEIA_SIG_BAD_SIGNATURE,    //!< a manifest without its signature (or the reverse), or not signed by a listed key
	LEIA_SIG_NOT_LISTED,       //!< the manifest is Leia's but does not list this file
	LEIA_SIG_MODIFIED,         //!< listed, but its hash differs: modified after signing
	LEIA_SIG_OTHER_SIGNER,     //!< Windows / macOS: validly signed, but not by Leia's certificate
	LEIA_SIG_UNSAFE_LOCATION,  //!< Linux: the file or a parent directory is not root-only
	LEIA_SIG_IO_ERROR,         //!< the file could not be opened or read
};

enum leia_sig_policy
{
	LEIA_SIG_POLICY_ENFORCE = 0,
	LEIA_SIG_POLICY_AUDIT,
};

//! "auto" | "enforce" | "audit", case-insensitive. False = not recognised (@p out untouched).
bool
leia_sig_parse_mode(const char *s, enum leia_sig_mode *out);

const char *
leia_sig_mode_str(enum leia_sig_mode mode);

//! What a status means, for a log line.
const char *
leia_sig_status_str(enum leia_sig_status status);

/*!
 * The policy for one candidate.
 *
 * @param mode               the SignatureCheck setting
 * @param windows            the Windows rule (auto = enforce); macOS uses it too
 * @param has_manifest       Linux: SIGNATURES or SIGNATURES.sig exists next to it
 * @param version_trusted    @p version came from a root-owned VERSION.txt
 * @param version            LEIA_SIG_VERSION packing; ignored when not trusted
 * @param min_signed_version LEIA_NEURD_MIN_SIGNED_VERSION_LINUX; 0 = unset
 * @param why                out: why this policy, a static string
 */
enum leia_sig_policy
leia_sig_decide(enum leia_sig_mode mode,
                bool windows,
                bool has_manifest,
                bool version_trusted,
                uint64_t version,
                uint64_t min_signed_version,
                const char **why);

//! Whether to load: verified, or the policy is audit.
static inline bool
leia_sig_admit(enum leia_sig_policy policy, enum leia_sig_status status)
{
	return status == LEIA_SIG_OK || policy == LEIA_SIG_POLICY_AUDIT;
}

#ifdef __APPLE__

//! The Apple team identifier of Leia's Developer ID Application certificate.
#define LEIA_NEURD_MAC_TEAM_ID "U94X68N2MW"

/*!
 * Code-signature check of @p path (a resolved path; the caller loads that path):
 * strict, offline, against "anchor apple generic and certificate
 * leaf[subject.OU] = @p team_id". Does NOT check the directory: the caller
 * also requires leia_sig_location_ok. @p signer receives the signature's team
 * identifier ("ad-hoc" for an ad-hoc signature, "" when unsigned or unknown).
 * @p os_status receives Security.framework's OSStatus (may be NULL).
 */
enum leia_sig_status
leia_sig_check_mac(const char *path, const char *team_id, char *signer, size_t signer_cap, int32_t *os_status);

#endif

#ifndef _WIN32

//! Leia's NeurD Linux signing keys (raw Ed25519 public keys).
extern const uint8_t kLeiaNeurdPublicKeys[][32];
extern const size_t kLeiaNeurdPublicKeyCount;

struct leia_sig_report
{
	enum leia_sig_status signature; //!< the manifest check alone
	bool has_manifest;              //!< SIGNATURES or SIGNATURES.sig exists next to the file
	bool location_ok;               //!< the file and its parents are root-only (see trusted_uid)
	char location_why[192];         //!< why not, when !location_ok
	char resolved[4096];            //!< the file that was checked: links resolved; load THIS path
};

/*!
 * Check @p path against the manifest next to the file it resolves to.
 *
 * @param keys / key_count  accepted Ed25519 public keys (kLeiaNeurdPublicKeys in production)
 * @param trusted_uid       owner required of the file and its parents (0 in production)
 * @param stop_dir          last directory checked going up ("/" or NULL in production;
 *                          tests stop at their own temporary root)
 */
void
leia_sig_check_posix(const char *path,
                     const uint8_t (*keys)[32],
                     size_t key_count,
                     uint32_t trusted_uid,
                     const char *stop_dir,
                     struct leia_sig_report *out);

/*!
 * One status for a report: the signature's, else UNSAFE_LOCATION when the
 * file or a parent is not root-only, else OK.
 */
enum leia_sig_status
leia_sig_report_status(const struct leia_sig_report *r);

/*!
 * @p resolved_path and every parent up to @p stop_dir are owned by
 * @p trusted_uid, not symlinks and not group- or world-writable. @p why says
 * which one fails.
 */
bool
leia_sig_location_ok(const char *resolved_path, uint32_t trusted_uid, const char *stop_dir, char *why, size_t why_cap);

#else // _WIN32

/*!
 * Authenticode check of @p path (UTF-8), through @p file_handle when not NULL
 * (a HANDLE the caller opened and keeps open until it has loaded the file).
 * @p signer receives the leaf's organisation (or "" when unsigned).
 * @p wvt_status receives WinVerifyTrust's result (may be NULL).
 */
enum leia_sig_status
leia_sig_check_win(const char *path, void *file_handle, char *signer, size_t signer_cap, long *wvt_status);

#endif

#ifdef __cplusplus
}
#endif
