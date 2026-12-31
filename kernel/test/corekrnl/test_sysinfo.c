/*
 * Tests for QuerySystemInformation() (syscall/querysysteminformation.c), using the kernel's side of it, which makes the
 * answer that the system call copies out. (There is no user address space to test the copy with yet; see test_user_copy.c.)
 */

#include <_test.h>
#include <common.h>
#include <timer.h>
#include <string.h>
#include <usersys.h>
#include <syscall.h>
#include <errno.h>

static int Query(size_t type, size_t out_size, void* buffer, size_t* size) {
    return KeGetSystemInformation(type, buffer, out_size, size);
}

static void TestCpuTimes(void) {
    uint8_t buffer[KE_SYSINFO_BUFFER_SIZE];
    size_t size = 0;
    CHECK(Query(SYSINFO_CPU_TIMES, sizeof(struct cpu_times), buffer, &size) == 0);
    CHECK(size == sizeof(struct cpu_times));
    struct cpu_times first;
    memcpy(&first, buffer, sizeof(first));
    CHECK(first.num_cpus >= 1);
    CHECK(first.time_since_boot > 0);
    CHECK(first.idle + first.system <= first.time_since_boot * first.num_cpus + 1000000000ULL);

    /* It only ever goes forwards. */
    KeSleepMilli(100);
    struct cpu_times second;
    CHECK(Query(SYSINFO_CPU_TIMES, sizeof(struct cpu_times), buffer, &size) == 0);
    memcpy(&second, buffer, sizeof(second));
    CHECK(second.time_since_boot >= first.time_since_boot);
    CHECK(second.idle >= first.idle);
    CHECK(second.system >= first.system);
    CHECK(second.num_cpus == first.num_cpus);

    /* A buffer bigger than the answer is fine (and one smaller gets as much as fits, as the type can grow). */
    CHECK(Query(SYSINFO_CPU_TIMES, 4 * sizeof(struct cpu_times), buffer, &size) == 0);
}

static void TestBadQueries(void) {
    uint8_t buffer[KE_SYSINFO_BUFFER_SIZE];
    size_t size;
    CHECK(Query(SYSINFO_CPU_TIMES, 0, buffer, &size) == EINVAL);
    CHECK(Query(SYSINFO_CPU_TIMES + 100, sizeof(struct cpu_times), buffer, &size) == EINVAL);
    CHECK(Query(0, sizeof(struct cpu_times), buffer, &size) == EINVAL);

    /* The older ones still work. */
    uint32_t cpus = 0;
    CHECK(Query(SYSINFO_CPU_COUNT, sizeof(cpus), buffer, &size) == 0);
    CHECK(size == sizeof(cpus));
    memcpy(&cpus, buffer, sizeof(cpus));
    CHECK(cpus >= 1);
}

void RunSysinfoTests(void) {
    RUN_TEST(TestCpuTimes);
    RUN_TEST(TestBadQueries);
    TRACE("sysinfo tests: ALL PASSED\n");
}
