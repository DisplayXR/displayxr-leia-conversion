// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Windows: Authenticode check of NeurD.dll before it is loaded. See
 *         leia_neurd_sig.h.
 *
 * WinVerifyTrust (WINTRUST_ACTION_GENERIC_VERIFY_V2) offline: no revocation
 * check and cached URL retrieval only, so a host never waits on the network.
 * A valid chain is not enough (any publisher can sign a DLL): the leaf's
 * organisation must be Leia's, and one certificate above the leaf must be an
 * issuing CA whose public key is pinned here. Every NeurD release for Windows
 * since 0.4.0 is signed this way (checked on 0.4.6, the provider's default
 * floor: O=Leia, Inc., issued by DigiCert Trusted G4 Code Signing RSA4096
 * SHA384 2021 CA1).
 */

#include "leia_neurd_sig.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

//! The organisation (O=) of Leia's code-signing certificate.
static const wchar_t kLeiaOrganization[] = L"Leia, Inc.";

/*!
 * SHA-256 of the DER SubjectPublicKeyInfo of the CAs allowed to issue Leia's
 * code-signing certificate. A pin on the intermediate survives renewals of
 * Leia's own certificate. If Leia's certificate ever comes from another
 * intermediate, add its pin here in a provider release before NeurD ships
 * signed with it. To compute:
 *   openssl x509 -inform DER -in ca.cer -noout -pubkey | openssl pkey -pubin -outform DER | openssl dgst -sha256
 */
static const unsigned char kLeiaIssuerPins[][32] = {
    // DigiCert Trusted G4 Code Signing RSA4096 SHA384 2021 CA1 (valid to 2036-04-28)
    {0x44, 0x48, 0xd3, 0x01, 0xcc, 0xe6, 0x84, 0x50, 0x00, 0xda, 0x99, 0xfa, 0xf2, 0xb7, 0x0b, 0xaf,
     0x36, 0x37, 0x60, 0x1e, 0x9e, 0x1f, 0x94, 0x01, 0x37, 0x94, 0x3f, 0xe8, 0x11, 0xa9, 0xab, 0x32},
};

static BOOL
matches_issuer_pin(PCCERT_CONTEXT cert)
{
	BYTE *spki = NULL;
	DWORD spki_len = 0;
	BYTE hash[32];
	DWORD hash_len = sizeof(hash);
	BOOL match = FALSE;
	if (!CryptEncodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, &cert->pCertInfo->SubjectPublicKeyInfo,
	                         CRYPT_ENCODE_ALLOC_FLAG, NULL, &spki, &spki_len)) {
		return FALSE;
	}
	if (CryptHashCertificate2(L"SHA256", 0, NULL, spki, spki_len, hash, &hash_len) && hash_len == sizeof(hash)) {
		for (size_t i = 0; i < sizeof(kLeiaIssuerPins) / sizeof(kLeiaIssuerPins[0]) && !match; i++) {
			match = memcmp(hash, kLeiaIssuerPins[i], sizeof(hash)) == 0;
		}
	}
	LocalFree(spki);
	return match;
}

enum leia_sig_status
leia_sig_check_win(const char *path, void *file_handle, char *signer, size_t signer_cap, long *wvt_status)
{
	if (signer != NULL && signer_cap > 0) {
		signer[0] = '\0';
	}
	if (wvt_status != NULL) {
		*wvt_status = 0;
	}
	if (path == NULL || path[0] == '\0') {
		return LEIA_SIG_IO_ERROR;
	}
	const int wn = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
	if (wn <= 0) {
		return LEIA_SIG_IO_ERROR;
	}
	wchar_t *wpath = (wchar_t *)malloc((size_t)wn * sizeof(wchar_t));
	if (wpath == NULL || MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, wn) != wn) {
		free(wpath);
		return LEIA_SIG_IO_ERROR;
	}

	WINTRUST_FILE_INFO file;
	ZeroMemory(&file, sizeof(file));
	file.cbStruct = sizeof(file);
	file.pcwszFilePath = wpath;
	// Verified through the handle the caller loads from: nobody can write the
	// file while the caller holds it (it is opened without FILE_SHARE_WRITE).
	file.hFile = file_handle != NULL ? (HANDLE)file_handle : NULL;

	WINTRUST_DATA data;
	ZeroMemory(&data, sizeof(data));
	data.cbStruct = sizeof(data);
	data.dwUIChoice = WTD_UI_NONE;
	data.fdwRevocationChecks = WTD_REVOKE_NONE; // no network at every start
	data.dwUnionChoice = WTD_CHOICE_FILE;
	data.pFile = &file;
	data.dwStateAction = WTD_STATEACTION_VERIFY;
	data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

	GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
	const LONG st = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &data);
	if (wvt_status != NULL) {
		*wvt_status = (long)st;
	}

	enum leia_sig_status result;
	if (st == TRUST_E_NOSIGNATURE || st == TRUST_E_SUBJECT_FORM_UNKNOWN || st == TRUST_E_PROVIDER_UNKNOWN) {
		result = LEIA_SIG_UNSIGNED;
	} else if (st == TRUST_E_BAD_DIGEST) {
		result = LEIA_SIG_MODIFIED;
	} else if (st != ERROR_SUCCESS) {
		result = LEIA_SIG_BAD_SIGNATURE; // untrusted root, expired without timestamp, malformed, ...
	} else {
		CRYPT_PROVIDER_DATA *prov = WTHelperProvDataFromStateData(data.hWVTStateData);
		CRYPT_PROVIDER_SGNR *sgnr = prov != NULL ? WTHelperGetProvSignerFromChain(prov, 0, FALSE, 0) : NULL;
		PCCERT_CONTEXT leaf = (sgnr != NULL && sgnr->csCertChain > 0) ? sgnr->pasCertChain[0].pCert : NULL;
		if (leaf == NULL) {
			result = LEIA_SIG_BAD_SIGNATURE;
		} else {
			wchar_t org[256] = {0};
			CertGetNameStringW(leaf, CERT_NAME_ATTR_TYPE, 0, (void *)szOID_ORGANIZATION_NAME, org,
			                   (DWORD)(sizeof(org) / sizeof(org[0])));
			if (signer != NULL && signer_cap > 0) {
				WideCharToMultiByte(CP_UTF8, 0, org, -1, signer, (int)signer_cap, NULL, NULL);
				signer[signer_cap - 1] = '\0';
			}
			if (wcscmp(org, kLeiaOrganization) != 0) {
				result = LEIA_SIG_OTHER_SIGNER;
			} else {
				result = LEIA_SIG_OTHER_SIGNER; // until an issuing CA matches a pin
				for (DWORD i = 1; i < sgnr->csCertChain && result != LEIA_SIG_OK; i++) {
					if (matches_issuer_pin(sgnr->pasCertChain[i].pCert)) {
						result = LEIA_SIG_OK;
					}
				}
			}
		}
	}

	data.dwStateAction = WTD_STATEACTION_CLOSE;
	WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &data);
	free(wpath);
	return result;
}

#else

// Not empty on other platforms (ISO C forbids an empty translation unit).
typedef int leia_neurd_sig_win_unused;

#endif // _WIN32
