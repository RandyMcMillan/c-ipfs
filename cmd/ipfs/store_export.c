/*
 * store_export.c — relay-swarm phase 4: the nostr event store as
 * content-addressed state (docs/PLAN_RELAY_SWARM.md).
 *
 * store-export: import <repo>/nostr/events.jsonl through an offline node
 * (the store becomes a content-addressed unixfs file), write a CAR at
 * <repo>/nostr/events.car (or --output), print the root CID, and
 * optionally announce it as a kind-1064 event on one or more relays so
 * peers can discover and pin the snapshot.
 *
 * store-import: read a CAR written by store-export (or any node that has
 * the blocks), extract the root file, validate every line scans as a
 * nostr event, and atomically replace <repo>/nostr/events.jsonl (the
 * previous log is kept as events.jsonl.bak-<ts>). After import the
 * daemon rebuilds its index on restart; a running daemon keeps serving
 * its in-memory index until then.
 *
 * Separate TU from the nostr module sources for the same reason as
 * crawl_export.c: the node-side headers cannot share a unit with
 * c-libnostr headers.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ipfs/core/ipfs_node.h"
#include "ipfs/importer/importer.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/car/car.h"
#include "ipfs/cid/cid.h"
#include "ipfs/nostr/store.h"
#include "ipfs/nostr/event.h"
#include "ipfs/nostr/nostr_client.h"
#include "ipfs/crypto/hex.h"
#include "ipfs/crypto/security.h"
#include "ipfs/cmd/ipfs/nostr.h"

static int store_export_count_lines(const char* path, size_t* count_out)
{
	FILE* f = fopen(path, "rb");
	if (f == NULL)
		return 0;
	size_t n = 0;
	char buf[NOSTR_STORE_MAX_EVENT + 2];
	while (fgets(buf, sizeof(buf), f) != NULL) {
		if (buf[0] != '\n' && buf[0] != '\0')
			n++;
	}
	fclose(f);
	*count_out = n;
	return 1;
}

/* Build and publish the kind-1064 snapshot announcement directly. A
 * recursive ipfs_nostr("publish") call would nest a second ~2MB
 * struct NostrEvent frame (256 tags x 16 elems x 512 bytes embedded by
 * value) and overflow an 8MB main-thread stack — measured as a chkstk
 * guard-page fault on the re-entry prologue. */
static int announce_snapshot(const char* repo_path, const char* const* relays,
                             int nrelays, const char* cid_b58)
{
	void* ctx = ipfs_nostr_context_new();
	if (ctx == NULL)
		return 0;

	/* same persistent-identity contract as the nostr verb: one key per
	 * repo home, created on first use */
	struct NostrKey key;
	char identity_path[1100];
	snprintf(identity_path, sizeof(identity_path), "%s/nostr.key", repo_path);
	char stored[80] = {0};
	int loaded = 0;
	FILE* kf = fopen(identity_path, "rb");
	if (kf != NULL) {
		if (fread(stored, 1, sizeof(stored) - 1, kf) > 0)
			loaded = ipfs_nostr_key_from_hex(ctx, stored, &key);
		fclose(kf);
	}
	if (!loaded) {
		if (!ipfs_nostr_key_generate(ctx, &key)) {
			ipfs_nostr_context_free(ctx);
			return 0;
		}
		char hex_tmp[65];
		hex_encode(key.seckey, 32, hex_tmp, sizeof(hex_tmp));
		hex_tmp[64] = '\0';
		kf = fopen(identity_path, "wb");
		if (kf != NULL) {
			fchmod(fileno(kf), 0600);
			fwrite(hex_tmp, 1, 64, kf);
			fclose(kf);
		}
		ipfs_crypto_secure_wipe(hex_tmp, sizeof(hex_tmp));
	}

	struct NostrEvent *ev = (struct NostrEvent*)calloc(1, sizeof(*ev));
	if (ev == NULL) {
		ipfs_nostr_context_free(ctx);
		return 0;
	}
	ipfs_nostr_event_init(ev);
	int ok = ipfs_nostr_event_make_ipfs_content(ctx, &key, cid_b58,
	                                            "c-ipfs nostr store snapshot", ev);
	char* json = NULL;
	if (ok) {
		json = (char*)malloc(65536);
		if (json == NULL)
			ok = 0;
	}
	if (ok && !ipfs_nostr_event_to_json(ev, json, 65536))
		ok = 0;
	if (ok) {
		int published = 0;
		for (int i = 0; i < nrelays; i++) {
			if (ipfs_nostr_relay_publish(relays[i], json) == 0)
				published++;
		}
		ok = published > 0;
	}
	free(json);
	free(ev);
	ipfs_nostr_context_free(ctx);
	return ok;
}

int ipfs_cli_store_export(const char* repo_path, const char* output_car, int publish,
                          const char* const* relays, int nrelays,
                          char* out_cid, size_t out_cid_cap)
{
	if (out_cid && out_cid_cap > 0)
		out_cid[0] = '\0';

	char events_path[1100];
	snprintf(events_path, sizeof(events_path), "%s/nostr/events.jsonl", repo_path);
	struct stat st;
	if (stat(events_path, &st) != 0 || st.st_size == 0) {
		fprintf(stderr, "store-export: %s missing or empty — nothing to export\n",
		        events_path);
		return 0;
	}
	size_t nevents = 0;
	store_export_count_lines(events_path, &nevents);

	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(repo_path, &node)) {
		fprintf(stderr, "store-export: cannot open repo at %s\n", repo_path);
		return 0;
	}
	struct HashtableNode* root = NULL;
	size_t written = 0;
	if (!ipfs_import_file(NULL, events_path, &root, node, &written, 0) || root == NULL) {
		fprintf(stderr, "store-export: import failed\n");
		ipfs_node_free(node);
		return 0;
	}
	char b58[128] = {0};
	if (!ipfs_cid_hash_to_base58(root->hash, root->hash_size,
	                             (unsigned char*)b58, sizeof(b58))) {
		fprintf(stderr, "store-export: root CID encoding failed\n");
		ipfs_hashtable_node_free(root);
		ipfs_node_free(node);
		return 0;
	}
	if (out_cid != NULL && out_cid_cap > 0)
		snprintf(out_cid, out_cid_cap, "%s", b58);
	printf("store-export: root /ipfs/%s (%zu events, %zu bytes)\n", b58, nevents, written);
	ipfs_hashtable_node_free(root);

	char car_default[1200];
	const char* car_path = output_car;
	if (car_path == NULL || car_path[0] == '\0') {
		snprintf(car_default, sizeof(car_default), "%s/nostr/events.car", repo_path);
		car_path = car_default;
	}
	FILE* cf = fopen(car_path, "wb");
	if (cf == NULL) {
		fprintf(stderr, "store-export: cannot write %s\n", car_path);
		ipfs_node_free(node);
		return 0;
	}
	struct Cid* root_cid = NULL;
	if (ipfs_cid_decode_hash_from_base58((const unsigned char*)b58, strlen(b58), &root_cid) &&
	    root_cid != NULL) {
		size_t nblocks = 0;
		if (ipfs_car_export(node->repo, root_cid, cf, &nblocks))
			printf("store-export: CAR %s (%zu blocks)\n", car_path, nblocks);
		else
			fprintf(stderr, "store-export: CAR export failed\n");
		ipfs_cid_free(root_cid);
	} else {
		fprintf(stderr, "store-export: root CID decode failed\n");
	}
	fclose(cf);

	if (publish && nrelays > 0) {
		if (announce_snapshot(repo_path, relays, nrelays, b58))
			printf("store-export: announced %s on %d relay(s)\n", b58, nrelays);
		else
			fprintf(stderr, "store-export: relay announce failed\n");
	}

	ipfs_node_free(node);
	return 1;
}

int ipfs_cli_store_import(const char* repo_path, const char* car_path)
{
	if (car_path == NULL || car_path[0] == '\0') {
		fprintf(stderr, "store-import: --car <path> required\n");
		return 0;
	}
	FILE* cf = fopen(car_path, "rb");
	if (cf == NULL) {
		fprintf(stderr, "store-import: cannot read %s\n", car_path);
		return 0;
	}

	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(repo_path, &node)) {
		fprintf(stderr, "store-import: cannot open repo at %s\n", repo_path);
		fclose(cf);
		return 0;
	}
	struct Cid** roots = NULL;
	size_t nroots = 0, nblocks = 0;
	if (!ipfs_car_import(node->repo, cf, &roots, &nroots, &nblocks) || nroots != 1) {
		fprintf(stderr, "store-import: CAR import failed (roots=%zu)\n", nroots);
		if (roots != NULL)
			ipfs_car_roots_free(roots, nroots);
		fclose(cf);
		ipfs_node_free(node);
		return 0;
	}
	fclose(cf);
	char* cid_str = NULL;
	if (!ipfs_cid_to_string(roots[0], &cid_str))
		cid_str = NULL;

	char tmp_path[1200];
	snprintf(tmp_path, sizeof(tmp_path), "%s/nostr/.events.import-%ld", repo_path,
	         (long)getpid());
	/* the exporter takes the base58 string form, not the binary multihash;
	 * the nostr dir may not exist yet in a fresh repo (fopen would fail) */
	{
		char nostr_dir[1100];
		snprintf(nostr_dir, sizeof(nostr_dir), "%s/nostr", repo_path);
		if (mkdir(nostr_dir, 0755) != 0 && errno != EEXIST) {
			fprintf(stderr, "store-import: cannot create %s\n", nostr_dir);
			free(cid_str);
			ipfs_car_roots_free(roots, nroots);
			ipfs_node_free(node);
			return 0;
		}
	}
	if (cid_str == NULL ||
	    !ipfs_exporter_to_file((const unsigned char*)cid_str, tmp_path, node)) {
		fprintf(stderr, "store-import: cannot extract root file from CAR\n");
		free(cid_str);
		ipfs_car_roots_free(roots, nroots);
		ipfs_node_free(node);
		return 0;
	}
	ipfs_car_roots_free(roots, nroots);

	/* every non-empty line must scan as a nostr event before we trust it */
	FILE* tf = fopen(tmp_path, "rb");
	if (tf == NULL) {
		fprintf(stderr, "store-import: cannot read extracted file\n");
		free(cid_str);
		ipfs_node_free(node);
		return 0;
	}
	char line[NOSTR_STORE_MAX_EVENT + 2];
	size_t nevents = 0;
	int bad = 0;
	while (fgets(line, sizeof(line), tf) != NULL) {
		if (line[0] == '\n' || line[0] == '\0')
			continue;
		char id[65];
		if (!ipfs_nostr_event_scan(line, id, NULL, NULL, NULL)) {
			bad = 1;
			break;
		}
		nevents++;
	}
	fclose(tf);
	if (bad || nevents == 0) {
		fprintf(stderr, "store-import: extracted content failed validation "
		                "(%zu events, bad=%d)\n", nevents, bad);
		unlink(tmp_path);
		free(cid_str);
		ipfs_node_free(node);
		return 0;
	}

	char dest_path[1100];
	snprintf(dest_path, sizeof(dest_path), "%s/nostr/events.jsonl", repo_path);
	char bak_path[1200];
	struct stat st;
	if (stat(dest_path, &st) == 0) {
		snprintf(bak_path, sizeof(bak_path), "%s/nostr/events.jsonl.bak-%lld",
		         repo_path, (long long)time(NULL));
		if (rename(dest_path, bak_path) != 0) {
			fprintf(stderr, "store-import: cannot back up existing store\n");
			unlink(tmp_path);
			free(cid_str);
			ipfs_node_free(node);
			return 0;
		}
	}
	if (rename(tmp_path, dest_path) != 0) {
		fprintf(stderr, "store-import: cannot install %s: %s\n", dest_path,
		        strerror(errno));
		unlink(tmp_path);
		free(cid_str);
		ipfs_node_free(node);
		return 0;
	}

	printf("store-import: /ipfs/%s -> %s (%zu events, %zu blocks)\n",
	       cid_str != NULL ? cid_str : "?", dest_path, nevents, nblocks);
	free(cid_str);
	ipfs_node_free(node);
	return 1;
}
