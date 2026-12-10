#ifndef IPFS_IPLD_DAG_JSON_H
#define IPFS_IPLD_DAG_JSON_H

#include <stddef.h>
#include <stdint.h>

#include "ipfs/ipld/dag_cbor.h"

/* Convert dag-json text ({" / ": "<cid>"} links and {"/": {"$bytes": "<b64>"}}
 * byte strings) to canonical DAG-CBOR bytes. Returns 1 on success (caller
 * frees *out with free()), 0 on malformed JSON / invalid link / bad base64. */
int ipfs_ipld_dag_json_to_cbor(const char* json, size_t json_len, uint8_t** out, size_t* out_len);

/* Render canonical DAG-CBOR bytes as compact dag-json. Returns 1 on success
 * (caller frees *out with free(); NUL-terminated, *out_len excludes NUL). */
int ipfs_ipld_cbor_to_dag_json(const uint8_t* cbor, size_t cbor_len, char** out, size_t* out_len);

/* Render an already-decoded DagCborValue tree as compact dag-json. */
int ipfs_ipld_value_to_dag_json(const struct DagCborValue* v, char** out, size_t* out_len);

#endif
