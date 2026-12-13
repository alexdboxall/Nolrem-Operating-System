#include <module.h>
#include <common.h>
#include <string.h>
#include <heap.h>
#include <sem.h>
#include <mutex.h>
#include <errno.h>

/*
 * Symbol name atoms (see module.h).
 *
 * An atom is an index into `atoms`. Index 0 is never used, so that 0 can mean 'no atom'. Each entry is
 * known by a 63 bit hash of the name, and also keeps the name itself if anyone ever gave it. Entries are
 * found through `buckets` (chained by index through `chain`), and a released entry goes on the free list
 * (which is also chained through `chain`).
 *
 * A name that is only known as a hash matches whatever name hashes to that. Two *different* names that
 * happen to have the same hash only stay apart if both were given as names, as then they can be compared.
 */

struct atom_entry {
    uint64_t hash;
    char* name;             /* NULL if only the hash is known */
    uint32_t refs;          /* 0 = on the free list */
    uint32_t chain;
};

#define ATOM_BUCKETS        8        /* a power of two */
#define ATOM_INITIAL_CAP    16

static struct mutex atom_mtx;
static struct atom_entry* atoms;
static uint32_t atom_cap;
static uint32_t atom_next;              /* the first never used index */
static uint32_t atom_free_head;
static uint32_t atom_buckets[ATOM_BUCKETS];

pageable void KeInitModuleSymbolAtoms(void) {
    KeInitStaticMutex(&atom_mtx);
    atoms = NULL;
    atom_cap = 0;
    atom_next = 1;
    atom_free_head = 0;
    memset(atom_buckets, 0, sizeof(atom_buckets));
}

export uint64_t KeHashModuleSymbolName(const char* name) {
    uint64_t hash = 0xcbf29ce484222325;     // FNV-1a 64-bit offset basis
    const uint64_t prime = 0x100000001b3;   // FNV-1a 64-bit prime
    for (int i = 0; name[i]; ++i) {
        hash ^= (uint8_t) name[i];
        hash *= prime;
    }
    return hash & 0x7FFF'FFFF'FFFF'FFFFULL;
}

static uint32_t* KeAtomBucket(uint64_t hash) {
    return &atom_buckets[(uint32_t) (hash ^ (hash >> 32)) & (ATOM_BUCKETS - 1)];
}

/* Whether what we were asked for could be the entry. Hash-only on either side matches anything. */
static bool KeIsAtomMatch(const struct atom_entry* e, uint64_t hash, const char* name) {
    if (e->hash != hash) {
        return false;
    }
    return e->name == NULL || name == NULL || !strcmp(e->name, name);
}

/* The mutex must be held. */
static uint32_t KeFindAtomLocked(uint64_t hash, const char* name) {
    for (uint32_t i = *KeAtomBucket(hash); i != 0; i = atoms[i].chain) {
        if (KeIsAtomMatch(&atoms[i], hash, name)) {
            return i;
        }
    }
    return 0;
}

/* The mutex must be held. Returns false if there is no memory. */
static bool KeGrowAtomsLocked(void) {
    uint32_t new_cap = atom_cap == 0 ? ATOM_INITIAL_CAP : atom_cap * 2;
    struct atom_entry* bigger = ReallocHeap(atoms, new_cap * sizeof(struct atom_entry));
    if (bigger == NULL) {
        return false;
    }
    memset(&bigger[atom_cap], 0, (new_cap - atom_cap) * sizeof(struct atom_entry));
    atoms = bigger;
    atom_cap = new_cap;
    return true;
}

static modsymatom_t KeRefAtom(uint64_t hash, const char* name) {
    /* Copied before the lock, in case we need to keep it. */
    char* copy = NULL;
    if (name != NULL) {
        copy = KeStrdup(name);
        if (copy == NULL) {
            return MODSYMATOM_NONE;
        }
    }

    KeAcquireMutex(&atom_mtx, TIMEOUT_INFINITE);

    uint32_t index = KeFindAtomLocked(hash, name);
    if (index != 0) {
        atoms[index].refs++;
        if (copy != NULL && atoms[index].name == NULL) {
            /* Until now only the hash was known. */
            atoms[index].name = copy;
            copy = NULL;
        }
        KeReleaseMutex(&atom_mtx);
        if (copy != NULL) {
            FreeHeap(copy);
        }
        return index;
    }

    if (atom_free_head != 0) {
        index = atom_free_head;
        atom_free_head = atoms[index].chain;
    } else {
        if (atom_next >= atom_cap && !KeGrowAtomsLocked()) {
            KeReleaseMutex(&atom_mtx);
            FreeHeap(copy);
            return MODSYMATOM_NONE;
        }
        index = atom_next++;
    }

    uint32_t* bucket = KeAtomBucket(hash);
    atoms[index].hash = hash;
    atoms[index].name = copy;
    atoms[index].refs = 1;
    atoms[index].chain = *bucket;
    *bucket = index;

    KeReleaseMutex(&atom_mtx);
    return index;
}

export modsymatom_t KeRefModuleSymbolNameAtom(const char* name) {
    if (name == NULL) {
        return MODSYMATOM_NONE;
    }
    return KeRefAtom(KeHashModuleSymbolName(name), name);
}

export modsymatom_t KeRefModuleSymbolNameAtomHashed(uint64_t hash) {
    return KeRefAtom(hash & 0x7FFF'FFFF'FFFF'FFFFULL, NULL);
}

export void KeDerefModuleSymbolNameAtom(modsymatom_t atom) {
    KeAcquireMutex(&atom_mtx, TIMEOUT_INFINITE);
    if (atom == MODSYMATOM_NONE || atom >= atom_next || atoms[atom].refs == 0) {
        KeReleaseMutex(&atom_mtx);
        return;
    }
    if (--atoms[atom].refs != 0) {
        KeReleaseMutex(&atom_mtx);
        return;
    }

    /* Unlink from its bucket. */
    uint32_t* link = KeAtomBucket(atoms[atom].hash);
    while (*link != atom) {
        link = &atoms[*link].chain;
    }
    *link = atoms[atom].chain;

    char* name = atoms[atom].name;
    atoms[atom].name = NULL;
    atoms[atom].chain = atom_free_head;
    atom_free_head = atom;
    KeReleaseMutex(&atom_mtx);

    if (name != NULL) {
        FreeHeap(name);
    }
}

export modsymatom_t KeFindModuleSymbolNameAtom(const char* name) {
    if (name == NULL) {
        return MODSYMATOM_NONE;
    }
    uint64_t hash = KeHashModuleSymbolName(name);
    KeAcquireMutex(&atom_mtx, TIMEOUT_INFINITE);
    uint32_t index = KeFindAtomLocked(hash, name);
    KeReleaseMutex(&atom_mtx);
    return index;
}

/* For messages about a symbol: the name, if the atom has been given one. False if only its hash is known. */
export bool KeGetModuleSymbolNameAtomName(modsymatom_t atom, char* out, size_t out_size) {
    bool found = false;
    if (out_size == 0) {
        return false;
    }
    out[0] = 0;
    KeAcquireMutex(&atom_mtx, TIMEOUT_INFINITE);
    if (atom != MODSYMATOM_NONE && atom < atom_next && atoms[atom].refs != 0 && atoms[atom].name != NULL) {
        size_t len = strlen(atoms[atom].name);
        if (len >= out_size) {
            len = out_size - 1;
        }
        memcpy(out, atoms[atom].name, len);
        out[len] = 0;
        found = true;
    }
    KeReleaseMutex(&atom_mtx);
    return found;
}
