#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * An AVL tree of nodes that live inside the things they index (an intrusive tree), keyed by a number.
 *
 * The tree does no locking and no allocating, and owns nothing: the caller serialises access, and a node is the
 * caller's to free once it has been removed. Nothing in here ever dereferences anything but nodes that are in
 * the tree, so looking up a key from an untrusted source (a handle from usermode, say) is safe: the key is only
 * ever compared.
 *
 * Insertion, removal and lookup are O(log n). Operations are recursive, to a depth of the height of the tree
 * (at most about 1.44 * log2(n), so 45 for a billion nodes).
 */

struct avl_node {
    struct avl_node* left;
    struct avl_node* right;
    uintptr_t key;
    int8_t height;      /* 1 for a leaf */
};

/* Finds the node with this key, or NULL. */
struct avl_node* AvlFind(struct avl_node* root, uintptr_t key);

/* Puts `node` in the tree under `key` (setting its fields), which must not be in a tree already. Returns false, and
   does nothing, if there is already a node with this key (even if it is `node`). */
bool AvlInsert(struct avl_node** root, struct avl_node* node, uintptr_t key);

/* Takes the node with this key out of the tree and returns it, or returns NULL if there isn't one. */
struct avl_node* AvlRemove(struct avl_node** root, uintptr_t key);

/*
 * Calls `func` on every node, children first, so `func` may free the node it is given (nothing reads it afterwards).
 * The tree is gone after this: take it from its owner (set the root to NULL, under its lock) before calling this,
 * and `func` can then do whatever it likes without that lock.
 */
void AvlDestroy(struct avl_node* root, void(*func)(struct avl_node*, void*), void* context);

/* For tests and debugging: checks the order, the heights and the balance of every node. Returns how many
   nodes there are, or -1 if there is anything wrong with the tree. */
int AvlVerify(struct avl_node* root);
