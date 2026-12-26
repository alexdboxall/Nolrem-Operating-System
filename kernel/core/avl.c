#include <avl.h>

/* Deliberately uses nothing but its own header, so that it can be built and tested away from the kernel. */

static inline int Height(struct avl_node* n) {
    return n == NULL ? 0 : n->height;
}

static inline void UpdateHeight(struct avl_node* n) {
    int l = Height(n->left);
    int r = Height(n->right);
    n->height = (int8_t) (1 + (l > r ? l : r));
}

static struct avl_node* RotateRight(struct avl_node* y) {
    struct avl_node* x = y->left;
    y->left = x->right;
    x->right = y;
    UpdateHeight(y);
    UpdateHeight(x);
    return x;
}

static struct avl_node* RotateLeft(struct avl_node* x) {
    struct avl_node* y = x->right;
    x->right = y->left;
    y->left = x;
    UpdateHeight(x);
    UpdateHeight(y);
    return y;
}

/* Fixes the height of `n`, and rebalances it if one of its sides got two taller than the other. Returns the new
   root of that subtree. (Its children must already be balanced.) */
static struct avl_node* Rebalance(struct avl_node* n) {
    UpdateHeight(n);
    int balance = Height(n->left) - Height(n->right);
    if (balance > 1) {
        if (Height(n->left->left) < Height(n->left->right)) {
            n->left = RotateLeft(n->left);
        }
        return RotateRight(n);
    }
    if (balance < -1) {
        if (Height(n->right->right) < Height(n->right->left)) {
            n->right = RotateRight(n->right);
        }
        return RotateLeft(n);
    }
    return n;
}

struct avl_node* AvlFind(struct avl_node* n, uintptr_t key) {
    while (n != NULL) {
        if (key < n->key) {
            n = n->left;
        } else if (key > n->key) {
            n = n->right;
        } else {
            return n;
        }
    }
    return NULL;
}

static struct avl_node* Insert(struct avl_node* n, struct avl_node* node, bool* inserted) {
    if (n == NULL) {
        *inserted = true;
        return node;
    }
    if (node->key < n->key) {
        n->left = Insert(n->left, node, inserted);
    } else if (node->key > n->key) {
        n->right = Insert(n->right, node, inserted);
    } else {
        return n;       /* already there; *inserted is still false */
    }
    return *inserted ? Rebalance(n) : n;
}

bool AvlInsert(struct avl_node** root, struct avl_node* node, uintptr_t key) {
    /* Before touching `node`, which might be the one that is already there (and then these would unlink it). */
    if (AvlFind(*root, key) != NULL) {
        return false;
    }
    node->left = NULL;
    node->right = NULL;
    node->key = key;
    node->height = 1;

    bool inserted = false;
    *root = Insert(*root, node, &inserted);
    return inserted;   /* (always true, as it wasn't there) */
}

/* Takes the smallest node out of the subtree `n` (which isn't empty). Returns the new subtree, and puts that node
   in `*min`. */
static struct avl_node* RemoveMin(struct avl_node* n, struct avl_node** min) {
    if (n->left == NULL) {
        *min = n;
        return n->right;
    }
    n->left = RemoveMin(n->left, min);
    return Rebalance(n);
}

static struct avl_node* Remove(struct avl_node* n, uintptr_t key, struct avl_node** removed) {
    if (n == NULL) {
        return NULL;
    }
    if (key < n->key) {
        n->left = Remove(n->left, key, removed);
    } else if (key > n->key) {
        n->right = Remove(n->right, key, removed);
    } else {
        *removed = n;
        struct avl_node* left = n->left;
        struct avl_node* right = n->right;
        if (right == NULL) {
            return left;
        }
        /* Two children (or only a right one): the next node along takes its place. */
        struct avl_node* successor;
        right = RemoveMin(right, &successor);
        successor->left = left;
        successor->right = right;
        return Rebalance(successor);
    }
    return *removed != NULL ? Rebalance(n) : n;
}

struct avl_node* AvlRemove(struct avl_node** root, uintptr_t key) {
    struct avl_node* removed = NULL;
    *root = Remove(*root, key, &removed);
    if (removed != NULL) {
        removed->left = NULL;
        removed->right = NULL;
        removed->height = 0;
    }
    return removed;
}

void AvlDestroy(struct avl_node* n, void(*func)(struct avl_node*, void*), void* context) {
    if (n == NULL) {
        return;
    }
    /* Both are read before `func` gets its hands on `n`, which might free it. */
    struct avl_node* left = n->left;
    struct avl_node* right = n->right;
    AvlDestroy(left, func, context);
    AvlDestroy(right, func, context);
    func(n, context);
}

/* Returns the number of nodes in the subtree, or -1. `have_low`/`have_high` and `low`/`high` are the (exclusive)
   limits that the keys in it have to be within, from the nodes above. */
static int Verify(struct avl_node* n, bool have_low, uintptr_t low, bool have_high, uintptr_t high) {
    if (n == NULL) {
        return 0;
    }
    if ((have_low && n->key <= low) || (have_high && n->key >= high)) {
        return -1;
    }
    int l = Verify(n->left, have_low, low, true, n->key);
    int r = Verify(n->right, true, n->key, have_high, high);
    if (l < 0 || r < 0) {
        return -1;
    }
    int hl = Height(n->left);
    int hr = Height(n->right);
    if (n->height != 1 + (hl > hr ? hl : hr)) {
        return -1;
    }
    if (hl - hr > 1 || hr - hl > 1) {
        return -1;
    }
    return l + r + 1;
}

int AvlVerify(struct avl_node* root) {
    return Verify(root, false, 0, false, 0);
}
