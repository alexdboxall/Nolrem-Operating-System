#include "uprocess.h"
#include "format.h"
#include <usersys.h>
#include <errno.h>
#include <string.h>

int GetCurrentLocaleData(struct locale* loc_out) {
    if (loc_out == NULL) {
        SetLastError(EINVAL);
        return EINVAL;
    }
    struct userside_process_block* upb = GetUserProcessBlock();
    if (upb == NULL) {
        return GetLastError();
    }
    if (upb->locale == NULL) {
        SetLastError(ENODATA);
        return ENODATA;
    }
    memcpy(loc_out, upb->locale, sizeof(struct locale));
    return 0;
}
