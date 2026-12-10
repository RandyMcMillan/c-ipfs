#include <stdlib.h>
#include <string.h>
#include "ipfs/cid/cid.h"
#include "ipfs/util/errs.h"

struct CidSet *ipfs_cid_set_new ()
{
    return calloc(1, sizeof(struct CidSet));
}

void ipfs_cid_set_destroy (struct CidSet **set)
{
    struct CidSet *prev;

    if (set) {
        while (*set) {
            prev = *set;
            *set = (*set)->next;
            ipfs_cid_free (prev->cid);
            free (prev);
        }
    }
}

static struct CidSet *cid_set_node_new (const struct Cid *cid)
{
    struct CidSet *node = ipfs_cid_set_new();
    if (!node) {
        return NULL;
    }
    node->cid = ipfs_cid_copy(cid);
    if (!node->cid) {
        free(node);
        return NULL;
    }
    return node;
}

int ipfs_cid_set_add (struct CidSet *set, struct Cid *cid, int visit)
{
    if (!set || !cid || (cid->hash_length > 0 && !cid->hash)) {
        return ErrInvalidParam;
    }
    if (!set->cid) { // First item.
        set->cid = ipfs_cid_copy(cid);
        return set->cid ? 0 : ErrAllocFailed;
    }
    for (;;) {
        if ((set->cid->hash_length == cid->hash_length) &&
            (set->cid->hash_length == 0 ||
             memcmp(set->cid->hash, cid->hash, cid->hash_length)==0)) {
            // Already added.
            if (!visit) {
                // update with new cid (allocate before freeing old).
                struct Cid *copy = ipfs_cid_copy(cid);
                if (!copy) {
                    return ErrAllocFailed;
                }
                ipfs_cid_free(set->cid);
                set->cid = copy;
            }
            return 0;
        }
        if (!set->next) {
            set->next = cid_set_node_new(cid);
            return set->next ? 0 : ErrAllocFailed;
        }
        set = set->next;
    }
}

int ipfs_cid_set_has (struct CidSet *set, struct Cid *cid)
{
    if (!set || !cid || !set->cid) {
        return 0;
    }
    for (;;) {
        if ((set->cid->hash_length == cid->hash_length) &&
            (memcmp(set->cid->hash, cid->hash, cid->hash_length)==0)) {
            return 1; // has
        }
        if (!set->next) {
            return 0; // end without found.
        }
        set = set->next;
    }
    return 0;
}

int ipfs_cid_set_remove (struct CidSet *set, struct Cid *cid)
{
    struct CidSet *prev = set;

    if (!set || !cid || !set->cid) {
        return 0;
    }
    for (;;) {
        if ((set->cid->hash_length == cid->hash_length) &&
            (set->cid->hash_length == 0 ||
             memcmp(set->cid->hash, cid->hash, cid->hash_length)==0)) {
            if (prev == set) { // first item: move next node into head
                struct CidSet *next = set->next;
                struct Cid *removed = set->cid;
                if (!next) {
                    ipfs_cid_free(removed);
                    set->cid = NULL;
                    return 1;
                }
                set->cid = next->cid;
                set->next = next->next;
                next->cid = NULL;
                free(next);
                ipfs_cid_free(removed);
            } else {
                prev->next = set->next;
                ipfs_cid_free(set->cid);
                free(set);
            }
            return 1; // removed
        }
        if (!set->next) {
            return 0; // end without found.
        }
        prev = set;
        set = set->next;
    }
    return 0;
}

int ipfs_cid_set_len (struct CidSet *set)
{
    int len;

    for (len = 0 ; set && set->cid ; len++, set = set->next);

    return len;
}

unsigned char **ipfs_cid_set_keys (struct CidSet *set)
{
    int i, len=ipfs_cid_set_len(set);
    unsigned char **ret;

    ret = calloc((size_t)len+1, sizeof(*ret));
    if (ret) {
        for (i = 0 ; i < len && set && set->cid ; i++, set = set->next) {
            if (set->cid->hash) {
                ret[i] = calloc(1, set->cid->hash_length + 1);
                if (!ret[i]) {
                    for (int j = 0; j < i; j++) {
                        free(ret[j]);
                    }
                    free(ret);
                    return NULL;
                }
                memcpy(ret[i], set->cid->hash, set->cid->hash_length);
            }
        }
    }
    return ret;
}

int ipfs_cid_set_foreach (struct CidSet *set, int (*func)(struct Cid *))
{
    int err = 0;

    while (set) {
        if (set->cid) {
            err = func (set->cid);
            if (err) {
                return err;
            }
        }
        set = set->next;
    }

    return err;
}
