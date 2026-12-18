#pragma once

#include <vfs.h>
#include <common.h>
#include <filesystem.h>

int IsoMountCreator(struct file* raw_device, struct file** out);
void IsoInit(void);
