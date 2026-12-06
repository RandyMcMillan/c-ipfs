#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <pthread.h>
#include "libp2p/routing/dht_protocol.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/key.h"
#include "libp2p/utils/logger.h"
#include "ipfs/util/errs.h"
#include "ipfs/util/time.h"
#include "ipfs/namesys/pb.h"
#include "ipfs/ipld/dag_cbor.h"
#include "libp2p/crypto/encoding/base58.h"
#include "ipfs/namesys/verify.h"
#include "ipfs/namesys/publisher.h"

/**
 * Convert an ipns_entry into a char array for signing
 *
 * @param entry the ipns_entry
 * @returns a char array that contains the data from the ipns_entry
 */
char* ipns_entry_data_for_sig (struct ipns_entry *entry)
{
    char *ret;

    if (!entry || !entry->value || !entry->validity) {
        return NULL;
    }
    ret = calloc (1, strlen(entry->value) + strlen (entry->validity) + sizeof(IpnsEntry_ValidityType) + 1);
    if (ret) {
        strcpy(ret, entry->value);
        strcat(ret, entry->validity);
        if (entry->validityType) {
            memcpy(ret+strlen(entry->value)+strlen(entry->validity), entry->validityType, sizeof(IpnsEntry_ValidityType));
        } else {
            IpnsEntry_ValidityType default_type = IpnsEntry_EOL;
            memcpy(ret+strlen(entry->value)+strlen(entry->validity), &default_type, sizeof(IpnsEntry_ValidityType));
        }
    }
    return ret;
}

int ipns_selector_func (int *idx, struct ipns_entry ***recs, char *k, char **vals)
{
    int err = 0, i, c;

    if (!idx || !recs || !k || !vals) {
        return ErrInvalidParam;
    }

    for (c = 0 ; vals[c] ; c++); // count array

    *recs = calloc(c+1, sizeof (void*)); // allocate return array.
    if (!*recs) {
        return ErrAllocFailed;
    }
    for (i = 0 ; i < c ; i++) {
        (*recs)[i] = ipfs_namesys_pb_new_ipns_entry(); // alloc every record
        if (!(*recs)[i]) {
            return ErrAllocFailed;
        }
        // NOTE: vals are assumed to be null-terminated protobuf strings for now.
        // In a full implementation, lengths should be passed explicitly.
        if (!ipfs_namesys_pb_ipns_entry_decode((const unsigned char*)vals[i], strlen(vals[i]), &(*recs)[i])) {
            ipfs_namesys_ipnsentry_reset ((*recs)[i]); // make sure record is empty.
        }
    }
    return ipns_select_record(idx, *recs, vals);
}

/***
 * selects an ipns_entry record from a list
 *
 * @param idx the index of the found record
 * @param recs the records
 * @param vals the search criteria?
 * @returns 0 on success, otherwise error code
 */
int ipns_select_record (int *idx, struct ipns_entry **recs, char **vals)
{
    int i, best_i = -1;
    uint64_t best_seq = 0;
    struct timespec rt, bestt;

    if (!idx || !recs || !vals) {
        return ErrInvalidParam;
    }

    for (i = 0 ; recs[i] ; i++) {
        if (!(recs[i]->sequence) || *(recs[i]->sequence) < best_seq) {
            continue;
        }

        if (best_i == -1 || *(recs[i]->sequence) > best_seq) {
            best_seq = *(recs[i]->sequence);
            best_i = i;
        } else if (*(recs[i]->sequence) == best_seq) {
            if (ipfs_util_time_parse_RFC3339 (&rt, ipfs_namesys_pb_get_validity (recs[i])) != 0) {
                continue;
            }
            if (ipfs_util_time_parse_RFC3339 (&bestt, ipfs_namesys_pb_get_validity (recs[best_i])) != 0) {
                continue;
            }
            if (rt.tv_sec > bestt.tv_sec || (rt.tv_sec == bestt.tv_sec && rt.tv_nsec > bestt.tv_nsec)) {
                best_i = i;
            } else if (rt.tv_sec == bestt.tv_sec && rt.tv_nsec == bestt.tv_nsec) {
                if (strcmp(vals[i], vals[best_i]) > 0) {
                    best_i = i;
                }
            }
        }
    }
    if (best_i == -1) {
        return ErrNoRecord;
    }
    *idx = best_i;
    return 0;
}

/****
 * implements ValidatorFunc and verifies that the
 * given 'val' is an IpnsEntry and that that entry is valid.
 *
 * @param k
 * @param val
 * @returns 0 on success, otherwise an error code
 */
int ipns_validate_ipns_record (char *k, char *val)
{
    int err = 0;
    struct ipns_entry *entry = NULL;
    struct timespec ts, now;

    if (!k || !val) {
        return ErrInvalidParam;
    }

    if (!ipfs_namesys_pb_ipns_entry_decode((const unsigned char*)val, strlen(val), &entry)) {
        return ErrInvalidParam;
    }

    if (ipfs_namesys_pb_get_validity_type (entry) == IpnsEntry_EOL) {
        err = ipfs_util_time_parse_RFC3339 (&ts, ipfs_namesys_pb_get_validity (entry));
        if (err) {
            ipfs_namesys_ipnsentry_reset(entry);
            free(entry);
            return err;
        }
        if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
            struct timeval tv;
            gettimeofday(&tv, NULL);
            now.tv_sec = tv.tv_sec;
            now.tv_nsec = tv.tv_usec * 1000;
        }
        if (now.tv_sec > ts.tv_sec || (now.tv_sec == ts.tv_sec && now.tv_nsec > ts.tv_nsec)) {
            ipfs_namesys_ipnsentry_reset(entry);
            free(entry);
            return ErrExpiredRecord;
        }
    } else {
        ipfs_namesys_ipnsentry_reset(entry);
        free(entry);
        return ErrUnrecognizedValidity;
    }

    ipfs_namesys_ipnsentry_reset(entry);
    free(entry);
    return 0;
}

/**
 * Helper to copy values from one to another, allocating memory
 *
 * @param from the value to copy
 * @param from_size the size of from
 * @param to where to allocate memory and copy
 * @param to_size where to put the value of from_size in the new structure
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_namesys_copy_bytes(uint8_t* from, size_t from_size, uint8_t** to, size_t* to_size) {
	*to = (uint8_t*) malloc(from_size);
	if (*to == NULL) {
		return 0;
	}
	memcpy(*to, from, from_size);
	*to_size = from_size;
	return 1;
}

/**
 * Store the hash locally, and notify the network
 *
 * @param local_node the context
 * @param path the path (could be "/ipns" or "/ipfs")
 * @returns true(1) on success, false(0) otherwise
 */
/* Build a signed IPNS v2 record for path, protobuf-encode it, and store it
 * locally (so sequence numbers advance across both the DHT and pubsub
 * publish paths). Returns the encoded record via out params. */
int ipfs_namesys_build_signed_record(struct IpfsNode* local_node, char* path,
                                     unsigned char** out_pb, size_t* out_pb_size) {
	int retVal = 0;
	struct ipns_entry* entry = NULL;
	if (out_pb != NULL)
		*out_pb = NULL;
	if (out_pb_size != NULL)
		*out_pb_size = 0;
	unsigned char* pb_buffer = NULL;
	size_t pb_buffer_size = 0;
	char* sig_data = NULL;
	char* signed_msg = NULL;
	unsigned char* signature = NULL;
	size_t signature_size = 0;

	if (!local_node || !path) {
		return 0;
	}

	// Build the IPNS entry
	entry = ipfs_namesys_pb_new_ipns_entry();
	if (!entry) {
		goto exit;
	}

	// value — kubo normalizes a bare CID to "/ipfs/<cid>" at publish time;
	// resolvers (and our gateway's /ipns/ branch) expect the prefixed form
	if (path[0] == '/') {
		entry->value = strdup(path);
	} else {
		size_t vlen = strlen(path) + 7;
		entry->value = (char*)malloc(vlen);
		if (entry->value != NULL)
			snprintf(entry->value, vlen, "/ipfs/%s", path);
	}
	if (!entry->value) {
		goto exit;
	}

	// validityType = EOL
	entry->validityType = malloc(sizeof(int32_t));
	if (!entry->validityType) {
		goto exit;
	}
	*entry->validityType = IpnsEntry_EOL;

	// validity = current time + 24 hours, RFC3339 formatted
	struct timespec now;
	if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
		struct timeval tv;
		gettimeofday(&tv, NULL);
		now.tv_sec = tv.tv_sec;
		now.tv_nsec = tv.tv_usec * 1000;
	}
	now.tv_sec += 24 * 60 * 60; // 24 hours
	entry->validity = ipfs_util_time_format_RFC3339(&now);
	if (!entry->validity) {
		goto exit;
	}

	// sequence: load the last published record for this peer and increment,
	// so successive publishes supersede (Kubo semantics).
	uint64_t next_sequence = 1;
	{
		struct Cid* seq_cid = NULL;
		if (ipfs_cid_decode_hash_from_base58((unsigned char*)local_node->identity->peer->id,
		                                     local_node->identity->peer->id_size, &seq_cid)) {
			struct DatastoreRecord* prior = NULL;
			if (local_node->repo->config->datastore->datastore_get(
					seq_cid->hash, seq_cid->hash_length, &prior,
					local_node->repo->config->datastore)) {
				struct ipns_entry* prior_entry = NULL;
				if (ipfs_namesys_pb_ipns_entry_decode(prior->value, prior->value_size, &prior_entry)) {
					if (prior_entry->sequence != NULL)
						next_sequence = *prior_entry->sequence + 1;
					ipfs_namesys_ipnsentry_reset(prior_entry);
					free(prior_entry);
				}
				libp2p_datastore_record_free(prior);
			}
			ipfs_cid_free(seq_cid);
		}
	}
	entry->sequence = malloc(sizeof(uint64_t));
	if (!entry->sequence) {
		goto exit;
	}
	*entry->sequence = next_sequence;
	/* kubo's V2 cross-check requires TTL in the signed CBOR data, matching
	 * the protobuf field — 5 minutes in ns, kubo's publish default (#11). */
	entry->ttl = malloc(sizeof(uint64_t));
	if (!entry->ttl) {
		goto exit;
	}
	*entry->ttl = 300ULL * 1000ULL * 1000ULL * 1000ULL;
	libp2p_logger_debug("name", "publish: sequence=%llu\n", (unsigned long long)next_sequence);

	// Sign the entry — spec ipns_entry.proto (#48.1):
	//   field 2 signatureV1 = sign(value || validity || validityType)  [unprefixed]
	//   field 9 data        = CBOR map {Value, Validity, ValidityType, Sequence}
	//   field 8 signatureV2 = sign("ipns-signature:" || data)
	//   field 7 pubKey      = libp2p pubkey protobuf (RSA)
	sig_data = ipns_entry_data_for_sig(entry);
	if (!sig_data) {
		goto exit;
	}
	/* V1 signature: unprefixed concatenation (kubo verifies exactly this). */
	if (!libp2p_crypto_rsa_sign(&local_node->identity->private_key, sig_data, strlen(sig_data), &signature, &signature_size)) {
		goto exit;
	}
	entry->signature = (char*)signature;
	entry->signature_size = signature_size;
	signature = NULL; // ownership transferred to entry

	/* V2 data payload: CBOR map of the signed fields. */
	{
		struct DagCborValue* dmap = dag_cbor_value_new_map();
		if (dmap == NULL)
			goto exit;
		dag_cbor_value_map_set(dmap, "Value",
			dag_cbor_value_new_bytes((const uint8_t*)entry->value, entry->value ? strlen(entry->value) : 0));
		dag_cbor_value_map_set(dmap, "Validity",
			dag_cbor_value_new_bytes((const uint8_t*)entry->validity, entry->validity ? strlen(entry->validity) : 0));
		dag_cbor_value_map_set(dmap, "ValidityType",
			dag_cbor_value_new_int(entry->validityType ? *entry->validityType : 0));
		dag_cbor_value_map_set(dmap, "Sequence",
			dag_cbor_value_new_int(entry->sequence ? (int64_t)*entry->sequence : 0));
		dag_cbor_value_map_set(dmap, "TTL",
			dag_cbor_value_new_int(entry->ttl ? (int64_t)*entry->ttl : 0));
		uint8_t* cbor = NULL;
		size_t cbor_len = 0;
		int cok = dag_cbor_encode(dmap, &cbor, &cbor_len);
		dag_cbor_value_free(dmap);
		if (!cok || cbor == NULL)
			goto exit;
		entry->data = (char*)cbor;
		entry->data_size = cbor_len;
	}

	/* V2 signature: "ipns-signature:" + the data payload bytes. */
	if (signed_msg) free(signed_msg);
	signed_msg = malloc(IPNS_SIG_PREFIX_LEN + entry->data_size);
	if (!signed_msg) {
		goto exit;
	}
	memcpy(signed_msg, IPNS_SIG_PREFIX, IPNS_SIG_PREFIX_LEN);
	memcpy(signed_msg + IPNS_SIG_PREFIX_LEN, entry->data, entry->data_size);
	const size_t signed_msg_len = IPNS_SIG_PREFIX_LEN + entry->data_size;
	unsigned char* signature_v2 = NULL;
	size_t signature_v2_size = 0;
	if (!libp2p_crypto_rsa_sign(&local_node->identity->private_key, signed_msg, signed_msg_len, &signature_v2, &signature_v2_size)) {
		goto exit;
	}
	entry->signature_v2 = (char*)signature_v2;
	entry->signature_v2_size = signature_v2_size;

	/* Embed the publisher's public key for IPNS V2 verification. */
	struct PublicKey publisher_public_key;
	memset(&publisher_public_key, 0, sizeof(publisher_public_key));
	publisher_public_key.type = KEYTYPE_RSA;
	publisher_public_key.data = (unsigned char *)local_node->identity->private_key.public_key_der;
	publisher_public_key.data_size = local_node->identity->private_key.public_key_length;
	size_t publisher_pubkey_size = libp2p_crypto_public_key_protobuf_encode_size(&publisher_public_key);
	if (publisher_pubkey_size > 0) {
		entry->pubkey = malloc(publisher_pubkey_size);
		if (!entry->pubkey) {
			goto exit;
		}
		if (!libp2p_crypto_public_key_protobuf_encode(&publisher_public_key, (unsigned char *)entry->pubkey, publisher_pubkey_size, &entry->pubkey_size)) {
			free(entry->pubkey);
			entry->pubkey = NULL;
			entry->pubkey_size = 0;
			goto exit;
		}
	}

	// Encode to protobuf
	pb_buffer_size = 4096;
	pb_buffer = malloc(pb_buffer_size);
	if (!pb_buffer) {
		goto exit;
	}
	if (!ipfs_namesys_pb_ipns_entry_encode(entry, pb_buffer, pb_buffer_size, &pb_buffer_size)) {
		goto exit;
	}

	// store locally
	struct DatastoreRecord* record = libp2p_datastore_record_new();
	if (record == NULL)
		goto exit;

	// convert this peer id into a cid
	struct Cid* local_peer = NULL;

	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)local_node->identity->peer->id, local_node->identity->peer->id_size, &local_peer)) {
		libp2p_datastore_record_free(record);
		goto exit;
	}

	// key, which is the peer id
	if (!ipfs_namesys_copy_bytes(local_peer->hash, local_peer->hash_length, &record->key, &record->key_size)) {
		ipfs_cid_free(local_peer);
		libp2p_datastore_record_free(record);
		goto exit;
	}
	// value, which is the protobuf-encoded IPNS entry
	if (!ipfs_namesys_copy_bytes(pb_buffer, pb_buffer_size, &record->value, &record->value_size)) {
		ipfs_cid_free(local_peer);
		libp2p_datastore_record_free(record);
		goto exit;
	}

	if (!local_node->repo->config->datastore->datastore_put(record, local_node->repo->config->datastore)) {
		ipfs_cid_free(local_peer);
		libp2p_datastore_record_free(record);
		goto exit;
	}
	libp2p_datastore_record_free(record);
	ipfs_cid_free(local_peer);
	local_peer = NULL;

	if (out_pb != NULL && out_pb_size != NULL) {
		*out_pb = pb_buffer;
		*out_pb_size = pb_buffer_size;
		pb_buffer = NULL; /* ownership moves to the caller */
	}
	retVal = 1;

exit:
	if (entry) {
		ipfs_namesys_ipnsentry_reset(entry);
		free(entry);
	}
	if (pb_buffer) {
		free(pb_buffer);
	}
	if (sig_data) {
		free(sig_data);
	}
	if (signature) {
		free(signature);
	}
	if (signed_msg) {
		free(signed_msg);
	}
	return retVal;
}
/* DHT propagation runs on its own thread: send_message_nearest_x dials
 * live peers and can block for minutes, which used to hang the HTTP API's
 * name/publish until the connection died. The record is already signed and
 * stored locally by build_signed_record, so the publish result does not
 * depend on propagation. */
struct ipns_dht_put_args {
	struct IpfsNode* node;
	struct KademliaMessage* msg;
};

static void* ipns_dht_put_thread(void* arg) {
	struct ipns_dht_put_args* a = (struct ipns_dht_put_args*)arg;
	if (a != NULL) {
		/* #11: the legacy nearest-x sender's join_swarm dialer cannot
		 * establish sessions against v2 listeners anymore, so the IPNS
		 * PUT_VALUE silently went nowhere — kubo never received the
		 * record and its name resolve found nothing (the root cause the
		 * name-resolve investigation was chasing). Ride the v2 announce
		 * path, same as ADD_PROVIDER. */
		extern int ipfs_routing_online_announce_nearest(struct IpfsRouting*, struct KademliaMessage*, int);
		if (a->node->routing != NULL)
			ipfs_routing_online_announce_nearest(a->node->routing, a->msg, 10);
		libp2p_message_free(a->msg);
		free(a);
	}
	return NULL;
}

int ipfs_namesys_publisher_publish(struct IpfsNode* local_node, char* path) {
	int retVal = 0;
	unsigned char* pb_buffer = NULL;
	size_t pb_buffer_size = 0;
	struct Cid* local_peer = NULL;
	struct KademliaMessage* msg = NULL;

	if (!ipfs_namesys_build_signed_record(local_node, path, &pb_buffer, &pb_buffer_size))
		goto exit;

	// for now, even if what is below fails because of not being connected, return TRUE
	retVal = 1;

	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)local_node->identity->peer->id, local_node->identity->peer->id_size, &local_peer))
		goto exit;

	/* kubo's IPNS record key is the STRING "/ipns/<b58-peer-id>" and the
	 * record author is the peer-id MULTIHASH bytes (b58-decoded id) — the
	 * bare digest we used before is invisible to kubo's lookups (#48.1) */
	char routing_key[192];
	if (!ipfs_namesys_routing_key(local_node->identity->peer->id, routing_key, sizeof(routing_key)))
		snprintf(routing_key, sizeof(routing_key), "/ipns/%s", local_node->identity->peer->id);
	unsigned char peer_mh[96];
	unsigned char* peer_mh_p = peer_mh;
	size_t peer_mh_len = libp2p_crypto_encoding_base58_decode_size(local_node->identity->peer->id_size);
	if (peer_mh_len == 0 || peer_mh_len > sizeof(peer_mh) ||
	    !libp2p_crypto_encoding_base58_decode((unsigned char*)local_node->identity->peer->id,
	                                          local_node->identity->peer->id_size, &peer_mh_p, &peer_mh_len))
		goto exit;

	/* store locally under BOTH key forms so our DHT serve path answers
	 * kubo's GET_VALUE (binary wire key) and legacy local lookups */
	{
		unsigned char bin_store_key[6 + 96];
		size_t bin_store_len = sizeof(bin_store_key);
		struct DatastoreRecord* srec = libp2p_datastore_record_new();
		if (srec != NULL) {
			if (ipfs_namesys_copy_bytes((unsigned char*)routing_key, strlen(routing_key), &srec->key, &srec->key_size) &&
			    ipfs_namesys_copy_bytes(pb_buffer, pb_buffer_size, &srec->value, &srec->value_size))
				local_node->repo->config->datastore->datastore_put(srec, local_node->repo->config->datastore);
			libp2p_datastore_record_free(srec);
		}
		if (ipfs_namesys_routing_key_binary(local_node->identity->peer->id, bin_store_key, &bin_store_len)) {
			struct DatastoreRecord* brec = libp2p_datastore_record_new();
			if (brec != NULL) {
				if (ipfs_namesys_copy_bytes(bin_store_key, bin_store_len, &brec->key, &brec->key_size) &&
				    ipfs_namesys_copy_bytes(pb_buffer, pb_buffer_size, &brec->value, &brec->value_size))
					local_node->repo->config->datastore->datastore_put(brec, local_node->repo->config->datastore);
				libp2p_datastore_record_free(brec);
			}
		}
	}

	// propagate to network
	// build the KademliaMessage
	msg = libp2p_message_new();
	if (msg == NULL) {
		goto exit;
	}
	msg->message_type = MESSAGE_TYPE_PUT_VALUE;
	msg->provider_peer_head = libp2p_utils_linked_list_new();
	msg->provider_peer_head->item = libp2p_peer_copy(local_node->identity->peer);
	/* The wire key is BINARY: "/ipns/" + raw multihash (kubo's validator
	 * does peer.IDFromBytes on the suffix — the b32 string form fails with
	 * "name is invalid"). And it must live at the MESSAGE level (kad field
	 * 2), not only inside the record. */
	unsigned char bin_key[6 + 96];
	size_t bin_key_len = sizeof(bin_key);
	if (!ipfs_namesys_routing_key_binary(local_node->identity->peer->id, bin_key, &bin_key_len))
		goto exit;
	if (!ipfs_namesys_copy_bytes(bin_key, bin_key_len, (unsigned char**)&msg->key, &msg->key_size)) {
		goto exit;
	}
	// msg->Libp2pRecord
	msg->record = libp2p_record_new();
	if (msg->record == NULL) {
		goto exit;
	}
	// KademliaMessage->Libp2pRecord->author (the peer-id multihash)
	if (!ipfs_namesys_copy_bytes(peer_mh, peer_mh_len, (unsigned char**)&msg->record->author, &msg->record->author_size)) {
		goto exit;
	}
	// KademliaMessage->Libp2pRecord->key (same binary routing key)
	if (!ipfs_namesys_copy_bytes(bin_key, bin_key_len, (unsigned char**)&msg->record->key, &msg->record->key_size)) {
		goto exit;
	}
	// KademliaMessage->Libp2pRecord->value (protobuf-encoded IPNS entry)
	if (!ipfs_namesys_copy_bytes(pb_buffer, pb_buffer_size, &msg->record->value, &msg->record->value_size)) {
		goto exit;
	}

	/* propagate to the DHT in the background — the record is signed and
	 * stored locally; a live-network send can block for minutes and must
	 * not hold the caller (HTTP API) hostage */
	struct ipns_dht_put_args* put_args = (struct ipns_dht_put_args*)calloc(1, sizeof(*put_args));
	if (put_args != NULL) {
		put_args->node = local_node;
		put_args->msg = msg;
		pthread_t tid;
		if (pthread_create(&tid, NULL, ipns_dht_put_thread, put_args) == 0) {
			pthread_detach(tid);
			msg = NULL; /* owned by the thread now */
		} else {
			free(put_args);
		}
	}


exit:
	if (msg != NULL)
		libp2p_message_free(msg);
	if (local_peer != NULL)
		ipfs_cid_free(local_peer);
	if (pb_buffer != NULL)
		free(pb_buffer);
	return retVal;
}

