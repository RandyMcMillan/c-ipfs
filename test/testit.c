#include <pthread.h>

#include "blocks/test_block.h"
#include "cid/test_cid.h"
#include "cmd/ipfs/test_init.h"
#include "core/test_api.h"
#include "core/test_api_gateway.h"
#include "core/test_api_kubo_rpc.h"
#include "core/test_ping.h"
#include "core/test_null.h"
#include "core/test_daemon.h"
#include "core/test_node.h"
#include "core/test_compat_go.h"
#include "exchange/test_bitswap.h"
#include "exchange/test_bitswap_request_queue.h"
#include "flatfs/test_flatfs.h"
#include "journal/test_journal.h"
#include "merkledag/test_merkledag.h"
#include "multibase/test_multibase.h"
#include "util/test_time.h"
#include "util/test_thread_pool.h"
#include "rbsr/test_rbsr.h"
#include "node/test_node.h"
#include "node/test_importer.h"
#include "car/test_car.h"
#include "node/test_resolver.h"
#include "repo/test_repo_bootstrap_peers.h"
#include "repo/test_repo_config.h"
#include "repo/test_repo_fsrepo.h"
#include "repo/test_repo_identity.h"
#include "routing/test_routing.h"
#include "routing/test_supernode.h"
#include "storage/test_ds_helper.h"
#include "storage/test_datastore.h"
#include "storage/test_blocks.h"
#include "storage/test_unixfs.h"
#include "libp2p/utils/logger.h"
#include "namesys/test_namesys.h"
#include "pin/test_pin.h"
#include "ipld/test_dag_cbor.h"
#include "ipld/test_fractal.h"
#include "pubsub/test_ipns_pubsub.h"
#include "crypto/test_crypto_verify.h"
#include "crypto/test_sha256_cross.h"
#include "crypto/test_chacha20_nip44.h"
#include "crypto/test_crypto_vectors.h"
#include "crypto/test_secp256k1_nostril.h"
#include "nostr/test_crawl_sources.h"
#include "nostr/test_nostr_client_rx.h"
#include "nostr/test_nip01_neg.h"
#include "util/test_weeble.h"
#include "bitcoin/test_btc_relay.h"
#include "crypto/test_security.h"
#include "namesys/test_namesys_verify.h"
#include "cid/test_cid_v1.h"
#include "exchange/test_bitswap_future.h"
#include "pubsub/test_gossipsub.h"
#include "transport/test_transport.h"
#include "transport/test_dnsaddr_resolver.h"
#include "transport/test_swarm_dialer_v2_bridge.h"
#include "transport/test_tls_stream.h"
#include "transport/test_ws_stream.h"
#include "transport/test_quic_lifecycle.h"
#include "core/test_yamux_v2.h"
#include "identify/test_identify_v2.h"
#include "repo/test_repo_lock.h"
#include "nostr/test_nostr_ipfs_kinds.h"
#include "nostr/test_nostr_store.h"
#include "nostr/test_nostr_pip.h"
#include "nostr/test_negentropy.h"
#include "nostr/test_asmap.h"
#include "blocks/test_blockstore_shard.h"
#include "dnslink/test_dns_cache.h"
#include "path/test_path.h"
#include "ffi/test_ffi.h"

struct test {
	int index;
	const char* name;
	int (*func)(void);
	int part_of_suite;
	struct test* next;
};

struct test* first_test = NULL;
struct test* last_test = NULL;

int testit(const char* name, int (*func)(void)) {
	fprintf(stderr, "TESTING %s...\n", name);
	int retVal = func();
	if (retVal)
		fprintf(stderr, "%s success!\n", name);
	else
		fprintf(stderr, "** Uh oh! %s failed.** <------<<<\n", name);
	return retVal == 0;
}

int add_test(const char* name, int (*func)(void), int part_of_suite) {
	// create a new test
	struct test* t = (struct test*)malloc(sizeof(struct test));
	t->name = name;
	t->func = func;
	t->part_of_suite = part_of_suite;
	t->next = NULL;
	if (last_test == NULL)
		t->index = 0;
	else
		t->index = last_test->index + 1;
	// place it in the collection
	if (first_test == NULL) {
		first_test = t;
	} else {
		last_test->next = t;
	}
	last_test = t;
	if (last_test == NULL)
		return 0;
	return last_test->index;
}

int build_test_collection() {
	add_test("test_bitswap_new_free", test_bitswap_new_free, 1);
	add_test("test_bitswap_peer_request_queue_new", test_bitswap_peer_request_queue_new, 1);
	add_test("test_bitswap_network_handle_block_presence_cancel", test_bitswap_network_handle_block_presence_cancel, 1);
	add_test("test_bitswap_serve_want_type_have_and_dont_have", test_bitswap_serve_want_type_have_and_dont_have, 1);
	add_test("test_bitswap_serve_have_then_block_transition", test_bitswap_serve_have_then_block_transition, 1);
	add_test("test_wantlist_queue_done_processing_lifecycle", test_wantlist_queue_done_processing_lifecycle, 1);
	add_test("test_bitswap_message_120", test_bitswap_message_120, 1);
	add_test("test_bitswap_wantlist_wire_defaults", test_bitswap_wantlist_wire_defaults, 1);
	add_test("test_bitswap_message_100_110_wire", test_bitswap_message_100_110_wire, 1);
	add_test("test_bitswap_retrieve_file", test_bitswap_retrieve_file, 1);
	add_test("test_bitswap_retrieve_file_known_remote", test_bitswap_retrieve_file_known_remote, 0);
	add_test("test_bitswap_retrieve_file_remote", test_bitswap_retrieve_file_remote, 0);           // timing-sensitive multi-node; often hangs
	add_test("test_bitswap_retrieve_file_third_party", test_bitswap_retrieve_file_third_party, 0); // timing-sensitive multi-node; often hangs
	add_test("test_cid_new_free", test_cid_new_free, 3);
	add_test("test_cid_cast_multihash", test_cid_cast_multihash, 1);
	add_test("test_cid_cast_non_multihash", test_cid_cast_non_multihash, 1);
	add_test("test_cid_protobuf_encode_decode", test_cid_protobuf_encode_decode, 3);
	add_test("test_cid_v1_multibase_roundtrip", test_cid_v1_multibase_roundtrip, 3);
	add_test("test_cid_v1_rejects_unsupported_codec", test_cid_v1_rejects_unsupported_codec, 1);
	add_test("test_cid_identity_multihash_roundtrip", test_cid_identity_multihash_roundtrip, 1);
	add_test("test_cid_cross_language_vectors", test_cid_cross_language_vectors, 3);
	add_test("test_ipld_dag_cbor_link_encode_decode", test_ipld_dag_cbor_link_encode_decode, 1);
	add_test("test_ipld_dag_cbor_link_small_cid", test_ipld_dag_cbor_link_small_cid, 1);
	add_test("test_ipld_dag_cbor_link_large_cid", test_ipld_dag_cbor_link_large_cid, 1);
	add_test("test_ipld_dag_cbor_link_invalid_inputs", test_ipld_dag_cbor_link_invalid_inputs, 1);
	add_test("test_ipld_dag_cbor_link_decode_corrupt", test_ipld_dag_cbor_link_decode_corrupt, 1);
	add_test("test_dag_cbor_value_roundtrip", test_dag_cbor_value_roundtrip, 1);
	add_test("test_dag_cbor_decode_strict_and_bounds", test_dag_cbor_decode_strict_and_bounds, 1);
	add_test("test_ipld_dag_json_roundtrip", test_ipld_dag_json_roundtrip, 1);
	add_test("test_fractal_packetize_repair_vectors", test_fractal_packetize_repair_vectors, 1);
	add_test("test_fractal_mangled_slice_and_unrecoverable_pair", test_fractal_mangled_slice_and_unrecoverable_pair, 1);
	add_test("test_fractal_verbose_trace", test_fractal_verbose_trace, 1);
	add_test("test_fractal_large_internal_nodes_json_roundtrip", test_fractal_large_internal_nodes_json_roundtrip, 1);
	add_test("test_multibase_roundtrip_and_bounds", test_multibase_roundtrip_and_bounds, 1);
	add_test("test_util_time_rfc3339_strict", test_util_time_rfc3339_strict, 1);
	add_test("test_util_thread_pool_multi_pool_isolation", test_util_thread_pool_multi_pool_isolation, 1);
	add_test("test_rbsr_single_key_termination", test_rbsr_single_key_termination, 1);
	add_test("test_gossipsub_signature_verify", test_gossipsub_signature_verify, 3);
	add_test("test_ipns_pubsub_entry_parse_basic", test_ipns_pubsub_entry_parse_basic, 1);
	add_test("test_ipns_pubsub_topic_valid", test_ipns_pubsub_topic_valid, 1);
	add_test("test_ipns_pubsub_on_message_valid", test_ipns_pubsub_on_message_valid, 1);
	add_test("test_ipns_pubsub_on_message_wrong_topic", test_ipns_pubsub_on_message_wrong_topic, 1);
	add_test("test_ipns_pubsub_on_message_corrupt_data", test_ipns_pubsub_on_message_corrupt_data, 1);
	add_test("test_ipns_pubsub_entry_parse_null", test_ipns_pubsub_entry_parse_null, 1);
	add_test("test_crypto_verify_ed25519_invalid_inputs", test_crypto_verify_ed25519_invalid_inputs, 1);
	add_test("test_crypto_verify_secp256k1_invalid_inputs", test_crypto_verify_secp256k1_invalid_inputs, 1);
	add_test("test_crypto_verify_ed25519_roundtrip", test_crypto_verify_ed25519_roundtrip, 1);
	add_test("test_namesys_verify_entry_parse", test_namesys_verify_entry_parse, 1);
	add_test("test_namesys_verify_entry_parse_null", test_namesys_verify_entry_parse_null, 1);
	add_test("test_namesys_verify_entry_signature_invalid", test_namesys_verify_entry_signature_invalid, 1);
	add_test("test_namesys_verify_entry_signature_null", test_namesys_verify_entry_signature_null, 1);
	add_test("test_namesys_verify_entry_signature_valid_ed25519", test_namesys_verify_entry_signature_valid_ed25519, 1);
	add_test("test_namesys_verify_entry_signature_valid_rsa", test_namesys_verify_entry_signature_valid_rsa, 1);
	add_test("test_namesys_verify_ipns_record_rsa", test_namesys_verify_ipns_record_rsa, 1);
	add_test("test_secp256k1_nostril_ecdsa_roundtrip", test_secp256k1_nostril_ecdsa_roundtrip, 1);
	add_test("test_secp256k1_nostril_schnorr_roundtrip", test_secp256k1_nostril_schnorr_roundtrip, 1);
	add_test("test_secp256k1_nostril_openssl_cross_verify", test_secp256k1_nostril_openssl_cross_verify, 1);
	add_test("test_secp256k1_nostril_bip340_vectors", test_secp256k1_nostril_bip340_vectors, 1);
	add_test("test_security_validate_cid_valid", test_security_validate_cid_valid, 3);
	add_test("test_security_validate_cid_invalid_shell_injection", test_security_validate_cid_invalid_shell_injection, 1);
	add_test("test_security_validate_cid_invalid_path_traversal", test_security_validate_cid_invalid_path_traversal, 3);
	add_test("test_security_validate_cid_null", test_security_validate_cid_null, 1);
	add_test("test_security_validate_cid_too_short", test_security_validate_cid_too_short, 1);
	add_test("test_security_validate_hex_valid", test_security_validate_hex_valid, 1);
	add_test("test_security_validate_hex_invalid_char", test_security_validate_hex_invalid_char, 1);
	add_test("test_security_validate_hex_wrong_len", test_security_validate_hex_wrong_len, 1);
	add_test("test_security_secure_wipe", test_security_secure_wipe, 1);
	add_test("test_core_api_startup_shutdown", test_core_api_startup_shutdown, 0); // CI-only glibc malloc assertion crash during daemon thread cleanup (exit 134)
	add_test("test_core_api_stop_closes_listener", test_core_api_stop_closes_listener, 1);
	add_test("test_core_api_object_cat", test_core_api_object_cat, 0);                           // timing-sensitive multi-node; often hangs
	add_test("test_core_api_object_cat_binary", test_core_api_object_cat_binary, 0);             // timing-sensitive multi-node; often hangs
	add_test("test_core_api_object_cat_large_binary", test_core_api_object_cat_large_binary, 0); // timing-sensitive multi-node; often hangs
	add_test("test_core_api_name_resolve", test_core_api_name_resolve, 0);                       // timing-sensitive multi-node; often hangs
	add_test("test_core_api_name_resolve_1", test_core_api_name_resolve_1, 0);
	add_test("test_core_api_name_resolve_2", test_core_api_name_resolve_2, 0);
	add_test("test_core_api_name_resolve_3", test_core_api_name_resolve_3, 0);
	add_test("test_core_http_name_resolve_long_path", test_core_http_name_resolve_long_path, 1);
	add_test("test_api_gateway_cat", test_api_gateway_cat, 1);   // in-process HTTP gateway /ipfs/<cid>
	add_test("test_api_gateway_ipns", test_api_gateway_ipns, 1); // in-process HTTP gateway /ipns/<name>
	add_test("test_api_gateway_directory_redirect", test_api_gateway_directory_redirect, 1);
	add_test("test_api_gateway_directory_index", test_api_gateway_directory_index, 1);
	add_test("test_api_gateway_raw_module_mime_and_bytes", test_api_gateway_raw_module_mime_and_bytes, 1);
	add_test("test_api_gateway_format_raw", test_api_gateway_format_raw, 1);
	add_test("test_api_gateway_head", test_api_gateway_head, 1);
	add_test("test_api_gateway_dnslink", test_api_gateway_dnslink, 1);
	add_test("test_api_gateway_keepalive", test_api_gateway_keepalive, 1);
	add_test("test_api_kubo_rpc_id", test_api_kubo_rpc_id, 3);
	add_test("test_api_kubo_rpc_version", test_api_kubo_rpc_version, 3);
	add_test("test_api_kubo_rpc_pubsub_multipart", test_api_kubo_rpc_pubsub_multipart, 3);
	add_test("test_api_kubo_rpc_pubsub_stream_ndjson", test_api_kubo_rpc_pubsub_stream_ndjson, 3);
	add_test("test_api_kubo_rpc_origin_check", test_api_kubo_rpc_origin_check, 3);
	add_test("test_api_kubo_rpc_cors_preflight", test_api_kubo_rpc_cors_preflight, 3);
	add_test("test_api_kubo_rpc_concurrent_stop", test_api_kubo_rpc_concurrent_stop, 3);
	add_test("test_api_kubo_rpc_chunked_add", test_api_kubo_rpc_chunked_add, 3);
	add_test("test_api_kubo_rpc_config_show_proof", test_api_kubo_rpc_config_show_proof, 0);
	add_test("test_api_kubo_rpc_config_show_redacted", test_api_kubo_rpc_config_show_redacted, 0);
	add_test("test_core_api_id", test_core_api_id, 0);               // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_version", test_core_api_version, 0);     // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_block_get", test_core_api_block_get, 0); // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_block_put", test_core_api_block_put, 0); // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_api_read_all_content_length", test_api_read_all_content_length, 1);
	add_test("test_core_api_cat", test_core_api_cat, 0);                       // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_dht_findprovs", test_core_api_dht_findprovs, 0);   // DHT network query blocks indefinitely without live peers
	add_test("test_core_api_pin_add", test_core_api_pin_add, 0);               // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_pin_ls", test_core_api_pin_ls, 0);                 // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_repo_gc", test_core_api_repo_gc, 0);               // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_add", test_core_api_add, 0);                       // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_dag_get", test_core_api_dag_get, 0);               // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_dag_put", test_core_api_dag_put, 0);               // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_get", test_core_api_get, 0);                       // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_core_api_ls", test_core_api_ls, 0);                         // CI heap-corruption crash (segfault / glibc malloc assertion) during repo init + HTTP request
	add_test("test_daemon_startup_shutdown", test_daemon_startup_shutdown, 0); // CI-only glibc malloc assertion crash during daemon thread cleanup (exit 134)
	add_test("test_datastore_list_journal", test_datastore_list_journal, 0);   // depends on repo at ./tmp/.ipfs which no suite test creates
	add_test("test_journal_db", test_journal_db, 1);
	add_test("test_journal_encode_decode", test_journal_encode_decode, 1);
	add_test("test_journal_handle_message_framing", test_journal_handle_message_framing, 1);
	add_test("test_journal_server_1", test_journal_server_1, 0);
	add_test("test_journal_server_2", test_journal_server_2, 0);
	add_test("test_repo_config_new", test_repo_config_new, 3);
	add_test("test_repo_config_init", test_repo_config_init, 1);
	add_test("test_repo_config_write", test_repo_config_write, 1);
	add_test("test_repo_config_identity_new", test_repo_config_identity_new, 1);
	add_test("test_repo_config_identity_private_key", test_repo_config_identity_private_key, 1);
	add_test("test_repo_fsrepo_write_read_block", test_repo_fsrepo_write_read_block, 3);
	add_test("test_repo_fsrepo_build", test_repo_fsrepo_build, 1);
	add_test("test_repo_init_config_import", test_repo_init_config_import, 1);
	add_test("test_repo_config_merge_json", test_repo_config_merge_json, 1);
	add_test("test_routing_supernode_start", test_routing_supernode_start, 1);
	add_test("test_routing_reprovide_self_only", test_routing_reprovide_self_only, 1);
	add_test("test_providerstore_ttl_dedup_and_bounds", test_providerstore_ttl_dedup_and_bounds, 3);
	add_test("test_get_init_command", test_get_init_command, 1);
	add_test("test_import_small_file", test_import_small_file, 3);
	add_test("test_import_large_file", test_import_large_file, 1); // kubo-exact CID since #31
	add_test("test_sha256_cross_impls", test_sha256_cross_impls, 1);
	add_test("test_chacha20_rfc8439_vector", test_chacha20_rfc8439_vector, 1);
	add_test("test_hmac_sha256_rfc4231", test_hmac_sha256_rfc4231, 1);
	add_test("test_hkdf_sha256_rfc5869", test_hkdf_sha256_rfc5869, 1);
	add_test("test_aes256_cbc_nist", test_aes256_cbc_nist, 1);
	add_test("test_base64_rfc4648", test_base64_rfc4648, 1);
	add_test("test_nip44_roundtrip", test_nip44_roundtrip, 1);
	add_test("test_weeble_zero_height_sentinel", test_weeble_zero_height_sentinel, 1);
	add_test("test_weeble_is_floored_seconds_per_block", test_weeble_is_floored_seconds_per_block, 1);
	add_test("test_wobble_cycles_and_wraps_with_height", test_wobble_cycles_and_wraps_with_height, 1);
	add_test("test_weeble_anchor_distinguishes_chain_states", test_weeble_anchor_distinguishes_chain_states, 1);
	add_test("test_btc_cadence_msg_roundtrip", test_btc_cadence_msg_roundtrip, 1);
	add_test("test_btc_cadence_msg_verify_real_window", test_btc_cadence_msg_verify_real_window, 1);
	add_test("test_btc_cadence_msg_rejects_tampered_pow", test_btc_cadence_msg_rejects_tampered_pow, 1);
	add_test("test_btc_cadence_msg_rejects_broken_linkage", test_btc_cadence_msg_rejects_broken_linkage, 1);
	add_test("test_btc_cadence_msg_rejects_wrong_tip", test_btc_cadence_msg_rejects_wrong_tip, 1);
	add_test("test_btc_cadence_msg_rejects_low_height", test_btc_cadence_msg_rejects_low_height, 1);
	add_test("test_btc_cadence_msg_rejects_implausible_height", test_btc_cadence_msg_rejects_implausible_height, 1);
	add_test("test_btc_cadence_msg_rejects_bad_framing", test_btc_cadence_msg_rejects_bad_framing, 1);
	add_test("test_btc_ua_default_shape", test_btc_ua_default_shape, 1);
	add_test("test_btc_ua_comment_inserted_before_trailing_slash", test_btc_ua_comment_inserted_before_trailing_slash, 1);
	add_test("test_btc_ua_sanitizes_core_safe_chars", test_btc_ua_sanitizes_core_safe_chars, 1);
	add_test("test_btc_ua_override_and_comment", test_btc_ua_override_and_comment, 1);
	add_test("test_car_roundtrip", test_car_roundtrip, 3);
	add_test("test_car_duplicate_roots_rejected", test_car_duplicate_roots_rejected, 3);
	add_test("test_car_import_rejects_bad_input", test_car_import_rejects_bad_input, 1);
	add_test("test_import_trickle_file", test_import_trickle_file, 1);
	add_test("test_repo_fsrepo_open_config", test_repo_fsrepo_open_config, 1);
	add_test("test_flatfs_get_directory", test_flatfs_get_directory, 1);
	add_test("test_flatfs_get_filename", test_flatfs_get_filename, 1);
	add_test("test_flatfs_get_full_filename", test_flatfs_get_full_filename, 1);
	add_test("test_flatfs_put_and_verify", test_flatfs_put_and_verify, 1);
	add_test("test_ds_key_from_binary", test_ds_key_from_binary, 1);
	add_test("test_blocks_new", test_blocks_new, 3);
	add_test("test_block_new_raw", test_block_new_raw, 3);
	add_test("test_block_validate", test_block_validate, 3);
	add_test("test_block_protobuf_decode_bounds", test_block_protobuf_decode_bounds, 3);
	add_test("test_repo_bootstrap_peers_init", test_repo_bootstrap_peers_init, 1);
	add_test("test_ipfs_datastore_put", test_ipfs_datastore_put, 1);
	add_test("test_datastore_ds_key_roundtrip", test_datastore_ds_key_roundtrip, 1);
	add_test("test_node", test_node, 1);
	add_test("test_node_link_encode_decode", test_node_link_encode_decode, 1);
	add_test("test_node_encode_decode", test_node_encode_decode, 1);
	add_test("test_node_peerstore", test_node_peerstore, 1);
	add_test("test_merkledag_add_data", test_merkledag_add_data, 3);
	add_test("test_merkledag_get_data", test_merkledag_get_data, 3);
	add_test("test_merkledag_add_node", test_merkledag_add_node, 1);
	add_test("test_merkledag_add_node_with_links", test_merkledag_add_node_with_links, 1);
	add_test("test_merkledag_traverse", test_merkledag_traverse, 1);
	add_test("test_merkledag_link_ordering", test_merkledag_link_ordering, 1);
	add_test("test_merkledag_decode_bounds_raw_blocks", test_merkledag_decode_bounds_raw_blocks, 1);
	// IPNS publish/resolve integration tests are flaky (non-deterministic signature
	// verification failures on both macOS and ubuntu-latest). Keep them disabled
	// from the default suite until the root cause is fixed.
	add_test("test_namesys_publisher_publish", test_namesys_publisher_publish, 0);
	add_test("test_namesys_publisher_sequence_increments", test_namesys_publisher_sequence_increments, 1);
	add_test("test_namesys_resolver_resolve", test_namesys_resolver_resolve, 0);
	add_test("test_ipns_signed_record_roundtrip", test_ipns_signed_record_roundtrip, 0);
	add_test("test_namesys_resolver_v1_rsa_roundtrip", test_namesys_resolver_v1_rsa_roundtrip, 0);
	add_test("test_namesys_resolver_v2_rsa_roundtrip", test_namesys_resolver_v2_rsa_roundtrip, 0);
	add_test("test_namesys_resolver_v2_ed25519_roundtrip", test_namesys_resolver_v2_ed25519_roundtrip, 0);
	add_test("test_namesys_resolver_expired_record_rejected", test_namesys_resolver_expired_record_rejected, 0);
	add_test("test_namesys_resolver_bad_signature_rejected", test_namesys_resolver_bad_signature_rejected, 0);
	add_test("test_resolver_get", test_resolver_get, 0);                                             // not working (test directory does not exist)
	add_test("test_resolver_remote_get", test_resolver_remote_get, 0);                               // not working (test directory does not exist)
	add_test("test_routing_find_peer", test_routing_find_peer, 0);                                   // uses offline node for FindPeer
	add_test("test_routing_provide", test_routing_provide, 0);                                       // CI segfault during daemon thread / swarm network read (exit 139)
	add_test("test_routing_find_providers", test_routing_find_providers, 0);                         // uses offline node for network FindProviders; needs online node or mock
	add_test("test_routing_put_value", test_routing_put_value, 0);                                   // LMDB txn conflict when daemon + API write collide; needs datastore concurrency fix
	add_test("test_routing_supernode_get_value", test_routing_supernode_get_value, 0);               // stubbed out (returns 0)
	add_test("test_routing_supernode_get_remote_value", test_routing_supernode_get_remote_value, 0); // stubbed out (returns 0)
	add_test("test_routing_retrieve_file_third_party", test_routing_retrieve_file_third_party, 0);   // timing-sensitive multi-node; often hangs
	add_test("test_routing_retrieve_large_file", test_routing_retrieve_large_file, 0);               // timing-sensitive multi-node; often hangs
	add_test("test_dht_utils_xor_distance", test_dht_utils_xor_distance, 1);
	add_test("test_kbucket_routing_table", test_kbucket_routing_table, 3);
	add_test("test_dht_backoff_delay", test_dht_backoff_delay, 0); // jitter-based; flakes in CI
	add_test("test_unixfs_encode_decode", test_unixfs_encode_decode, 3);
	add_test("test_unixfs_encode_decode_extended", test_unixfs_encode_decode_extended, 1);
	add_test("test_unixfs_decode_rejects_raw_text", test_unixfs_decode_rejects_raw_text, 1);
	add_test("test_unixfs_encode_smallfile", test_unixfs_encode_smallfile, 3);
	add_test("test_hamt_basic", test_hamt_basic, 1);
	add_test("test_hamt_persist", test_hamt_persist, 1);
	add_test("test_repo_config_atomic_write", test_repo_config_atomic_write, 3);
	add_test("test_pin_add_rm_load", test_pin_add_rm_load, 1);
	add_test("test_gc_collect", test_gc_collect, 1);
	add_test("test_ping", test_ping, 0);                                 // socket connect failed
	add_test("test_ping_remote", test_ping_remote, 0);                   // need to test more
	add_test("test_null_add_provider", test_null_add_provider, 0);       // need to test more
	add_test("test_compat_go_join_swarm", test_compat_go_join_swarm, 0); // remote must be running
	add_test("test_cid_from_string_v0", test_cid_from_string_v0, 1);
	add_test("test_cid_from_bytes_v0", test_cid_from_bytes_v0, 1);
	add_test("test_cid_compare_v1_multihash_vs_bare_digest", test_cid_compare_v1_multihash_vs_bare_digest, 1);
	add_test("test_cid_v1_decode_rejects_malformed", test_cid_v1_decode_rejects_malformed, 3);
	add_test("test_cid_protobuf_decode_bounds", test_cid_protobuf_decode_bounds, 3);
	add_test("test_cid_set_operations", test_cid_set_operations, 3);
	add_test("test_bitswap_future_create_resolve", test_bitswap_future_create_resolve, 1);
	add_test("test_bitswap_future_reject", test_bitswap_future_reject, 1);
	add_test("test_gossipsub_graft_roundtrip", test_gossipsub_graft_roundtrip, 3);
	add_test("test_gossipsub_sig_strike_ban", test_gossipsub_sig_strike_ban, 3);
	add_test("test_gossipsub_prune_roundtrip", test_gossipsub_prune_roundtrip, 3);
	add_test("test_nostr_ipfs_provider_kind", test_nostr_ipfs_provider_kind, 1);
	add_test("test_nostr_ipfs_pin_request_kind", test_nostr_ipfs_pin_request_kind, 1);
	add_test("test_nostr_ipfs_pin_confirm_kind", test_nostr_ipfs_pin_confirm_kind, 1);
	add_test("test_nostr_pip_event_builders", test_nostr_pip_event_builders, 1);
	add_test("test_negentropy_sync", test_negentropy_sync, 1);
	add_test("test_asmap_prefix_and_raw_codec", test_asmap_prefix_and_raw_codec, 1);
	add_test("test_nostr_crawl_source_parsing", test_nostr_crawl_source_parsing, 3);
	add_test("test_nostr_crawl_seeder_parse", test_nostr_crawl_seeder_parse, 3);
	add_test("test_nostr_crawl_probe_classify", test_nostr_crawl_probe_classify, 3);
	add_test("test_nostr_client_rx_framing", test_nostr_client_rx_framing, 3);
	add_test("test_nip01_neg_open_filtered", test_nip01_neg_open_filtered, 3);
	add_test("test_nostr_store", test_nostr_store, 1);
	add_test("test_nostr_event_large_content_roundtrip", test_nostr_event_large_content_roundtrip, 1);
	add_test("test_transport_stream_struct_size", test_transport_stream_struct_size, 1);
	add_test("test_transport_struct_size", test_transport_struct_size, 1);
	add_test("test_transport_quic_create_without_lsquic", test_transport_quic_create_without_lsquic, 1);
	add_test("test_transport_ws_create_without_libwebsockets", test_transport_ws_create_without_libwebsockets, 1);
	add_test("test_transport_registry_init_add_free", test_transport_registry_init_add_free, 1);
	add_test("test_transport_registry_remove", test_transport_registry_remove, 1);
	add_test("test_swarm_connect_v2_bridge", test_swarm_connect_v2_bridge, 0); // local loopback v2 bridge; passes on macOS but times out on ubuntu-latest CI (exit 124). needs root-cause fix before re-enabling.
	add_test("test_transport_registry_dial_no_match", test_transport_registry_dial_no_match, 1);
	add_test("test_transport_registry_dial_match", test_transport_registry_dial_match, 1);
	add_test("test_transport_registry_live_tcp_dial", test_transport_registry_live_tcp_dial, 0); // manual live integration; can be flaky under daemon startup timing
	add_test("test_dnsaddr_resolver_single_txt", test_dnsaddr_resolver_single_txt, 1);
	add_test("test_dnsaddr_resolver_recursion", test_dnsaddr_resolver_recursion, 1);
	add_test("test_dnsaddr_resolver_dns4_materialize", test_dnsaddr_resolver_dns4_materialize, 1);
	add_test("test_dnsaddr_resolver_no_records", test_dnsaddr_resolver_no_records, 1);
	add_test("test_dnsaddr_resolver_missing_dnsaddr_prefix", test_dnsaddr_resolver_missing_dnsaddr_prefix, 1);
	add_test("test_dnsaddr_bootstrap_peers_end_to_end", test_dnsaddr_bootstrap_peers_end_to_end, 1);
	add_test("test_yamux_v2_stream_roundtrip", test_yamux_v2_stream_roundtrip, 3);
	add_test("test_yamux_v2_ping", test_yamux_v2_ping, 1);
	add_test("test_yamux_v2_goaway", test_yamux_v2_goaway, 1);
	add_test("test_yamux_v2_teardown_wakes_blocked_readers", test_yamux_v2_teardown_wakes_blocked_readers, 1);
	add_test("test_yamux_v2_read_timeout", test_yamux_v2_read_timeout, 1);
	add_test("test_yamux_v2_fin_then_peer_shutdown_wakes_reader", test_yamux_v2_fin_then_peer_shutdown_wakes_reader, 3);
	add_test("test_yamux_v2_session_free_closes_idle_session", test_yamux_v2_session_free_closes_idle_session, 3);
	add_test("test_yamux_v2_window_update", test_yamux_v2_window_update, 1);
#ifdef HAS_LSQUIC
	add_test("test_tls_stream_v2_loopback", test_tls_stream_v2_loopback, 3);
	add_test("test_quic_listener_lifecycle_100x", test_quic_listener_lifecycle_100x, 3);
#endif
	add_test("test_ws_stream_v2_read_timeout", test_ws_stream_v2_read_timeout, 3);
	add_test("test_identify_v2_roundtrip", test_identify_v2_roundtrip, 1);
	add_test("test_repo_lock_create_free", test_repo_lock_create_free, 1);
	add_test("test_repo_lock_unlock_cycle", test_repo_lock_unlock_cycle, 1);
	add_test("test_blockstore_shard_put_get", test_blockstore_shard_put_get, 1);
	add_test("test_dns_cache_put_get", test_dns_cache_put_get, 1);
	add_test("test_dns_cache_miss", test_dns_cache_miss, 1);
	add_test("test_dns_cache_bounds_and_expiry", test_dns_cache_bounds_and_expiry, 1);
	add_test("test_path_from_cid_and_clean", test_path_from_cid_and_clean, 1);
	add_test("test_ffi_version", test_ffi_version, 3);
	add_test("test_ffi_init_repo_and_node_lifecycle", test_ffi_init_repo_and_node_lifecycle, 3);
	add_test("test_ffi_init_repo_relative_and_existing_dirs", test_ffi_init_repo_relative_and_existing_dirs, 3);
	add_test("test_ffi_unixfs_add_and_cat", test_ffi_unixfs_add_and_cat, 3);
	add_test("test_ffi_unixfs_add_bytes_with_progress", test_ffi_unixfs_add_bytes_with_progress, 1);
	add_test("test_ffi_block_put_get_stat", test_ffi_block_put_get_stat, 1);
	add_test("test_ffi_node_id", test_ffi_node_id, 3);
	add_test("test_ffi_run_command_on_node", test_ffi_run_command_on_node, 3);
	add_test("test_ffi_start_api_gateway", test_ffi_start_api_gateway, 3);
	add_test("test_ffi_init_repo_with_config_port_zero", test_ffi_init_repo_with_config_port_zero, 3);
	add_test("test_ffi_init_repo_with_config_skips_bootstrap_dns", test_ffi_init_repo_with_config_skips_bootstrap_dns, 3);
	add_test("test_ffi_empty_add_cat", test_ffi_empty_add_cat, 1);
	add_test("test_ffi_nostr_generate_key", test_ffi_nostr_generate_key, 1);
	add_test("test_ffi_nostr_get_public_key", test_ffi_nostr_get_public_key, 1);
	add_test("test_ffi_nostr_event_sign_and_verify", test_ffi_nostr_event_sign_and_verify, 1);
	add_test("test_ffi_git_init_and_head", test_ffi_git_init_and_head, 1);
	add_test("test_ffi_git_clone", test_ffi_git_clone, 1);
	add_test("test_ffi_git_no_shell_injection", test_ffi_git_no_shell_injection, 1);
	add_test("test_ffi_libp2p_host_new_close", test_ffi_libp2p_host_new_close, 1);
	add_test("test_ffi_libp2p_host_peer_id", test_ffi_libp2p_host_peer_id, 1);
	add_test("test_ffi_libp2p_host_listening_addrs", test_ffi_libp2p_host_listening_addrs, 1);
	add_test("test_ffi_libp2p_host_connect_self", test_ffi_libp2p_host_connect_self, 0); // self-connect hangs on both macOS and ubuntu-latest (exit 124); needs root-cause fix before re-enabling.
	return 1;
}

/**
 * Pull the next test name from the command line
 * @param the count of arguments on the command line
 * @param argv the command line arguments
 * @param arg_number the current argument we want
 * @returns a null terminated string of the next test or NULL
 */
char* get_test(int argc, char** argv, int arg_number) {
	char* retVal = NULL;
	char* ptr = NULL;
	if (argc > arg_number) {
		ptr = argv[arg_number];
		if (ptr[0] == '\'')
			ptr++;
		retVal = ptr;
		ptr = strchr(retVal, '\'');
		if (ptr != NULL)
			ptr[0] = 0;
	}
	return retVal;
}

struct test* get_test_by_index(int index) {
	struct test* current = first_test;
	while (current != NULL && current->index != index) {
		current = current->next;
	}
	return current;
}

struct test* get_test_by_name(const char* name) {
	struct test* current = first_test;
	while (current != NULL && strcmp(current->name, name) != 0) {
		current = current->next;
	}
	return current;
}

/**
 * run certain tests or run all
 */
int main(int argc, char** argv) {
	int counter = 0;
	int tests_ran = 0;
	char* test_name_wanted = NULL;
	int certain_tests = 0;
	int current_test_arg = 1;
	/* Quick mode (BATTERY_QUICK=1 or --quick): run only the critical subset
	 * (part_of_suite bit 2) — the edit-loop gate; the full battery stays the
	 * pre-push gate. add_test's third arg is a bitmask: 1 = default suite,
	 * 2 = quick subset (critical tests carry 3 = both). */
	int quick = 0;
	const char* qe = getenv("BATTERY_QUICK");
	if (qe != NULL && qe[0] != 0 && strcmp(qe, "0") != 0)
		quick = 1;
	if (argc > 1 && strcmp(argv[1], "--quick") == 0) {
		quick = 1;
		argc = 1; /* consumed */
	}
	if (argc > 1) {
		certain_tests = 1;
	}
	build_test_collection();
	if (certain_tests) {
		// certain tests were passed on the command line
		test_name_wanted = get_test(argc, argv, current_test_arg);
		while (test_name_wanted != NULL) {
			struct test* t = get_test_by_name(test_name_wanted);
			if (t != NULL) {
				tests_ran++;
				counter += testit(t->name, t->func);
			}
			test_name_wanted = get_test(argc, argv, ++current_test_arg);
		}
	} else {
		// run all tests that are part of this test suite (or the quick subset)
		struct test* current = first_test;
		while (current != NULL) {
			if (quick ? (current->part_of_suite & 2) : (current->part_of_suite & 1)) {
				tests_ran++;
				counter += testit(current->name, current->func);
			}
			current = current->next;
		}
	}
	if (tests_ran == 0)
		fprintf(stderr, "***** No tests found *****\n");
	else {
		if (counter > 0) {
			fprintf(stderr, "***** There were %d failed (out of %d) test(s) *****\n", counter, tests_ran);
		} else {
			fprintf(stderr, "All %d tests passed%s\n", tests_ran, quick ? " (quick subset)" : "");
		}
	}
	libp2p_logger_free();
	fclose(stdin);
	fclose(stdout);
	fclose(stderr);
	return counter == 0 ? 0 : 1;
}
