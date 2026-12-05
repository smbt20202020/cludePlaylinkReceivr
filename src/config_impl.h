#pragma once
/* Header-only on purpose: no CMake changes are needed. */
#include <obs-module.h>
#include <util/platform.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif
#include "generated_key.h"

static bool aes_gcm_decrypt(const uint8_t *key, const uint8_t *nonce, const uint8_t *tag,
			    const uint8_t *ct, ULONG ctlen, uint8_t *out)
{
	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_KEY_HANDLE hk = NULL;
	bool ok = false;
	ULONG res = 0;

	if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0) != 0)
		return false;
	if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
			      sizeof(BCRYPT_CHAIN_MODE_GCM), 0) != 0)
		goto done;
	if (BCryptGenerateSymmetricKey(alg, &hk, NULL, 0, (PUCHAR)key, 32, 0) != 0)
		goto done;

	BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
	BCRYPT_INIT_AUTH_MODE_INFO(info);
	info.pbNonce = (PUCHAR)nonce;
	info.cbNonce = 12;
	info.pbTag = (PUCHAR)tag;
	info.cbTag = 16;

	ok = BCryptDecrypt(hk, (PUCHAR)ct, ctlen, &info, NULL, 0, out, ctlen, &res, 0) == 0;
done:
	if (hk)
		BCryptDestroyKey(hk);
	BCryptCloseAlgorithmProvider(alg, 0);
	return ok;
}

static bool plr_load_url(char *out, size_t cap)
{
	char *path = obs_module_file("config.dat");
	if (!path)
		return false;
	FILE *f = os_fopen(path, "rb");
	bfree(path);
	if (!f)
		return false;

	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size < 29 || size > 4096) {
		fclose(f);
		return false;
	}
	uint8_t *buf = bmalloc((size_t)size);
	size_t rd = fread(buf, 1, (size_t)size, f);
	fclose(f);
	if (rd != (size_t)size) {
		bfree(buf);
		return false;
	}

	size_t ctlen = (size_t)size - 28;
	if (ctlen + 1 > cap) {
		bfree(buf);
		return false;
	}

	uint8_t key[32];
	for (int i = 0; i < 32; i++)
		key[i] = PLR_KEY_A[i] ^ PLR_KEY_B[i];

	bool ok = aes_gcm_decrypt(key, buf, buf + 12, buf + 28, (ULONG)ctlen, (uint8_t *)out);
	if (ok)
		out[ctlen] = 0;

	SecureZeroMemory(key, sizeof(key));
	bfree(buf);
	return ok;
}
#else
static bool plr_load_url(char *out, size_t cap)
{
	(void)out;
	(void)cap;
	return false;
}
#endif
