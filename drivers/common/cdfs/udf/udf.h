#pragma once

#include <vfs.h>
#include <common.h>
#include <filesystem.h>

int UdfMountCreator(struct file* raw_device, struct file** out);
void UdfInit(void);
