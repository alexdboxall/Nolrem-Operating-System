
#include <common.h>
#include <log.h>

typedef void initfunc_t(void);
extern initfunc_t* start_ctors[];
extern initfunc_t* end_ctors[];

__attribute__ ((constructor)) void x86DummyGlobalConstructor(void) {

}
 
pageable void ArchCallGlobalConstructors() {
    for (initfunc_t** p = start_ctors; p != end_ctors; p++) {
        (*p)();
    }
}
