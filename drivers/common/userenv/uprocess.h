#pragma once

#include <spinlock.h>

struct locale;
struct uapp;
struct heap;

struct userside_process_block {
    int process_id;
    struct locale* locale;
    struct uapp* app;
    struct heap* heap;
    struct spinlock lock;
};

/* This is a system call */
struct userside_process_block* GetUserProcessBlock(void);

