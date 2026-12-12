// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  macOS: code-signature check of libNeurD.dylib before it is loaded.
 *         See leia_neurd_sig.h.
 *
 * The macOS NeurD package (NeurD-Runtime-*-macos-arm64.pkg, first release
 * 0.5.2) carries no SIGNATURES manifest: every Mach-O in it is signed with
 * Leia's Developer ID Application certificate (team U94X68N2MW) under the
 * hardened runtime, and notarised. So the check is Apple's own: the static
 * code signature, validated strictly and offline, must satisfy
 *
 *   anchor apple generic and certificate leaf[subject.OU] = "<team>"
 *
 * i.e. a chain to Apple's root through Apple's Developer ID CA, with Leia's
 * team identifier in the leaf. Any other developer's valid signature, an
 * ad-hoc signature (what the linker puts on every arm64 build) or an Apple
 * platform binary fails the requirement. The caller additionally requires a
 * root-only directory (leia_sig_location_ok), as on Linux, so the file checked
 * is the file dlopen maps and its unsigned-looking neighbours are root's.
 */

#include "leia_neurd_sig.h"

#ifdef __APPLE__

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <stdio.h>
#include <string.h>

static void
copy_team(SecStaticCodeRef code, char *signer, size_t signer_cap)
{
	if (signer == NULL || signer_cap == 0) {
		return;
	}
	signer[0] = '\0';
	CFDictionaryRef info = NULL;
	if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) != errSecSuccess || info == NULL) {
		return;
	}
	CFTypeRef team = CFDictionaryGetValue(info, kSecCodeInfoTeamIdentifier);
	if (team != NULL && CFGetTypeID(team) == CFStringGetTypeID()) {
		CFStringGetCString((CFStringRef)team, signer, (CFIndex)signer_cap, kCFStringEncodingUTF8);
	} else if (CFDictionaryGetValue(info, kSecCodeInfoCertificates) == NULL &&
	           CFDictionaryGetValue(info, kSecCodeInfoIdentifier) != NULL) {
		snprintf(signer, signer_cap, "ad-hoc");
	}
	CFRelease(info);
}

enum leia_sig_status
leia_sig_check_mac(const char *path, const char *team_id, char *signer, size_t signer_cap, int32_t *os_status)
{
	if (signer != NULL && signer_cap > 0) {
		signer[0] = '\0';
	}
	if (os_status != NULL) {
		*os_status = 0;
	}
	if (path == NULL || path[0] == '\0' || team_id == NULL || team_id[0] == '\0') {
		return LEIA_SIG_IO_ERROR;
	}

	enum leia_sig_status result = LEIA_SIG_IO_ERROR;
	CFURLRef url = NULL;
	SecStaticCodeRef code = NULL;
	SecRequirementRef req = NULL;
	CFStringRef req_str = NULL;
	OSStatus st = errSecSuccess;

	url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, (const UInt8 *)path, (CFIndex)strlen(path),
	                                              false);
	if (url == NULL) {
		goto out;
	}
	st = SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &code);
	if (st != errSecSuccess || code == NULL) {
		// Not code at all (or unreadable): nothing that could carry Leia's signature.
		result = st == errSecCSUnsigned || st == errSecCSBadObjectFormat ? LEIA_SIG_UNSIGNED : LEIA_SIG_IO_ERROR;
		goto out;
	}
	copy_team(code, signer, signer_cap);

	req_str = CFStringCreateWithFormat(kCFAllocatorDefault, NULL,
	                                   CFSTR("anchor apple generic and certificate leaf[subject.OU] = \"%s\""),
	                                   team_id);
	if (req_str == NULL || SecRequirementCreateWithString(req_str, kSecCSDefaultFlags, &req) != errSecSuccess) {
		goto out;
	}
	// Strict, every architecture; no network (kSecCSNoNetworkAccess): a host never
	// waits on a revocation check, as on Windows.
	st = SecStaticCodeCheckValidity(code,
	                                kSecCSStrictValidate | kSecCSCheckAllArchitectures | kSecCSNoNetworkAccess,
	                                req);
	switch (st) {
	case errSecSuccess: result = LEIA_SIG_OK; break;
	case errSecCSUnsigned: result = LEIA_SIG_UNSIGNED; break;
	case errSecCSReqFailed: result = LEIA_SIG_OTHER_SIGNER; break;
	case errSecCSSignatureFailed:
	case errSecCSBadResource:
	case errSecCSResourcesInvalid:
	case errSecCSResourceDirectoryFailed:
	case errSecCSResourceRulesInvalid: result = LEIA_SIG_MODIFIED; break;
	default: result = LEIA_SIG_BAD_SIGNATURE; break;
	}

out:
	if (os_status != NULL) {
		*os_status = (int32_t)st;
	}
	if (req != NULL) {
		CFRelease(req);
	}
	if (req_str != NULL) {
		CFRelease(req_str);
	}
	if (code != NULL) {
		CFRelease(code);
	}
	if (url != NULL) {
		CFRelease(url);
	}
	return result;
}

#endif // __APPLE__
