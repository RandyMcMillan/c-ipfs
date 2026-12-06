#include "ipfs/nostr/giftwrap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <secp256k1.h>
#include <secp256k1_extrakeys.h>

#include "ipfs/crypto/hex.h"
#include "ipfs/crypto/random.h"
#include "ipfs/nostr/kind.h"
#include "ipfs/nostr/nip44.h"

#define NOSTR_KIND_GIFTWRAP 1059

static int seal_and_serialize(void *ctx, struct NostrKey *key,
                              struct NostrEvent *ev, char *json, size_t cap)
{
	unsigned char nbuf[65536];
	memcpy(ev->pubkey, key->pubkey, 32);
	if (!ipfs_nostr_event_commit(ev, nbuf, sizeof(nbuf)))
		return 0;
	if (!ipfs_nostr_event_sign(ctx, key, ev))
		return 0;
	return ipfs_nostr_event_to_json(ev, json, cap);
}

int ipfs_nostr_giftwrap(void *ctx, struct NostrKey *sender,
                        const unsigned char receiver_pubkey[32],
                        struct NostrEvent *rumor,
                        char *out_json, size_t out_cap,
                        unsigned char wrap_sec_out[32])
{
	static char rumor_json[65536], seal_json[65536];
	char receiver_hex[65];
	unsigned char nbuf[65536];

	/* rumor: sender pubkey + id, unsigned, no sig field */
	memcpy(rumor->pubkey, sender->pubkey, 32);
	if (!ipfs_nostr_event_commit(rumor, nbuf, sizeof(nbuf)))
		return 0;
	if (!ipfs_nostr_event_to_json_nosig(rumor, rumor_json, sizeof(rumor_json)))
		return 0;

	/* seal: nip44(sender -> receiver, rumor), signed by sender */
	static unsigned char seal_buf[131072];
	char *seal_content = NULL;
	ssize_t seal_len = 0;
	enum ndb_decrypt_result rc =
		nip44_encrypt(ctx, sender->seckey, receiver_pubkey,
			      (const unsigned char *)rumor_json,
			      (uint16_t)strlen(rumor_json),
			      seal_buf, sizeof(seal_buf), &seal_content, &seal_len);
	if (rc != NIP44_OK || !seal_content)
		return 0;
	seal_content[seal_len] = '\0'; /* nip44 output is not NUL-terminated */

	static struct NostrEvent seal; /* 2MB struct — keep off the stack */
	ipfs_nostr_event_init(&seal);
	seal.kind = NOSTR_KIND_SEAL;
	seal.created_at = rumor->created_at;
	ipfs_nostr_event_set_content(&seal, seal_content);
	if (!seal_and_serialize(ctx, sender, &seal, seal_json, sizeof(seal_json)))
		return 0;

	/* ephemeral wrap key */
	struct NostrKey wrap_key;
	secp256k1_context *sctx = (secp256k1_context *)ctx;
	do {
		if (!fill_random(wrap_key.seckey, 32))
			return 0;
	} while (!secp256k1_ec_seckey_verify(sctx, wrap_key.seckey));
	{
		secp256k1_keypair kp;
		secp256k1_xonly_pubkey xo;
		if (!secp256k1_keypair_create(sctx, &kp, wrap_key.seckey) ||
		    !secp256k1_keypair_xonly_pub(sctx, &xo, NULL, &kp))
			return 0;
		secp256k1_xonly_pubkey_serialize(sctx, wrap_key.pubkey, &xo);
	}

	/* wrap: nip44(ephemeral -> receiver, seal json), p-tag, signed ephemeral */
	static unsigned char wrap_buf[262144];
	char *wrap_content = NULL;
	ssize_t wrap_len = 0;
	rc = nip44_encrypt(ctx, wrap_key.seckey, receiver_pubkey,
			   (const unsigned char *)seal_json,
			   (uint16_t)strlen(seal_json),
			   wrap_buf, sizeof(wrap_buf), &wrap_content, &wrap_len);
	if (rc != NIP44_OK || !wrap_content)
		return 0;
	wrap_content[wrap_len] = '\0';

	hex_encode(receiver_pubkey, 32, receiver_hex, sizeof(receiver_hex));
	static struct NostrEvent wrap;
	ipfs_nostr_event_init(&wrap);
	wrap.kind = NOSTR_KIND_GIFTWRAP;
	wrap.created_at = rumor->created_at;
	ipfs_nostr_event_set_content(&wrap, wrap_content);
	if (!ipfs_nostr_tags_add(&wrap.tags, "p", receiver_hex))
		return 0;
	if (!seal_and_serialize(ctx, &wrap_key, &wrap, out_json, out_cap))
		return 0;

	if (wrap_sec_out)
		memcpy(wrap_sec_out, wrap_key.seckey, 32);
	return 1;
}
