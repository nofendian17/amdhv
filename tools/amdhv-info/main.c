/*
 * amdhv-info - talks to the loaded AMDHV kext.
 *
 *   amdhv-info                 CPU / SVM summary (same as `info`)
 *   amdhv-info info
 *   amdhv-info log [-f]        dump the kernel log ring, -f keeps following it
 *   amdhv-info stats           event counters
 *   amdhv-info level <0-5>     set kernel log level (root)
 *   amdhv-info selftest        verify SVM state on every CPU (root, needs amdhv_enable_svm=1)
 *   amdhv-info hv [status | mode 0|1|2 | sysctl 0|1 | tpr 0|1 | rescan]
 */
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../include/AMDHVShared.h"

/**
 * @brief Open an IOService connection to the loaded AMDHV kext.
 *
 * @return The io_connect_t result.
 */
static io_connect_t connect_kext(void)
{
    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(AMDHV_SERVICE_NAME));
    if (!svc) {
        fprintf(stderr, "AMDHV service not found. Is the kext loaded? (see README.md)\n");
        return IO_OBJECT_NULL;
    }

    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOServiceOpen failed: 0x%x\n", kr);
        return IO_OBJECT_NULL;
    }
    return conn;
}

/**
 * @brief Print the SVM feature names selected by a feature mask.
 *
 * @param f SVM feature mask.
 */
static void print_features(uint32_t f)
{
    static const struct {
        uint32_t bit;
        const char *name;
    } kFeatures[] = {
        { AMDHV_SVM_FEAT_NP, "NPT" },
        { AMDHV_SVM_FEAT_LBRV, "LbrVirt" },
        { AMDHV_SVM_FEAT_SVML, "SVMLock" },
        { AMDHV_SVM_FEAT_NRIPS, "NRIPS" },
        { AMDHV_SVM_FEAT_TSCRATE, "TscRateMsr" },
        { AMDHV_SVM_FEAT_VMCB_CLEAN, "VmcbClean" },
        { AMDHV_SVM_FEAT_FLUSH_BY_ASID, "FlushByAsid" },
        { AMDHV_SVM_FEAT_DECODE_ASSISTS, "DecodeAssists" },
        { AMDHV_SVM_FEAT_PAUSE_FILTER, "PauseFilter" },
        { AMDHV_SVM_FEAT_PAUSE_THRESH, "PauseFilterThreshold" },
        { AMDHV_SVM_FEAT_AVIC, "AVIC" },
        { AMDHV_SVM_FEAT_VVMSAVE, "vVMSAVE/VMLOAD" },
        { AMDHV_SVM_FEAT_VGIF, "vGIF" },
    };

    printf("  features     : 0x%08x\n", f);
    for (size_t i = 0; i < sizeof(kFeatures) / sizeof(kFeatures[0]); i++)
        printf("    [%c] %s\n", (f & kFeatures[i].bit) ? 'x' : ' ', kFeatures[i].name);
}

/**
 * @brief Print the CPU and SVM summary reported by the kext.
 *
 * @param conn Open kext connection.
 *
 * @return Zero on success, non-zero on error.
 */
static int cmd_info(io_connect_t conn)
{
    AMDHVInfo info;
    memset(&info, 0, sizeof(info));
    size_t outSize = sizeof(info);
    kern_return_t kr = IOConnectCallStructMethod(conn, kAMDHVMethodGetInfo, NULL, 0, &info, &outSize);
    if (kr != KERN_SUCCESS || outSize != sizeof(info)) {
        fprintf(stderr, "GetInfo failed: 0x%x (size %zu, expected %zu)\n", kr, outSize,
                sizeof(info));
        return 1;
    }

    if (info.abiVersion != AMDHV_ABI_VERSION)
        fprintf(stderr, "warning: kext ABI %u, tool ABI %u (rebuild one of them)\n",
                info.abiVersion, AMDHV_ABI_VERSION);

    printf("AMDHV kext (ABI %u)\n", info.abiVersion);
    printf("  CPU          : %s family 0x%x model 0x%x stepping %u\n",
           info.vendorIsAmd ? "AMD" : "non-AMD", info.cpuFamily, info.cpuModel, info.cpuStepping);
    printf("  logical CPUs : %u (SVM usable on %u, active on %u)\n", info.nCpus,
           info.nCpusSvmUsable, info.nCpusSvmActive);
    printf("  SVM          : %s\n", info.svmSupported ? "supported" : "NOT supported");
    printf("  BIOS disable : %s\n", info.svmDisabledByBios ? "YES (enable 'SVM Mode' in BIOS)" : "no");
    printf("  VM_CR.LOCK   : %u\n", info.svmLocked);
    printf("  SVM revision : %u\n", info.svmRevision);
    printf("  ASIDs        : %u\n", info.numAsids);
    print_features(info.svmFeatures);
    return 0;
}

/**
 * @brief Read the kernel log ring and optionally keep following it.
 *
 * @param conn Open kext connection.
 * @param follow Whether to keep reading after the ring is drained.
 *
 * @return Zero on success, non-zero on error.
 */
static int cmd_log(io_connect_t conn, int follow)
{
    static AMDHVLogChunk chunk;
    uint64_t cursor = 0;

    for (;;) {
        size_t outSize = sizeof(chunk);
        kern_return_t kr = IOConnectCallMethod(conn, kAMDHVMethodReadLog, &cursor, 1, NULL, 0, NULL,
                                               NULL, &chunk, &outSize);
        if (kr != KERN_SUCCESS || outSize != sizeof(chunk)) {
            fprintf(stderr, "ReadLog failed: 0x%x (size %zu, expected %zu)\n", kr, outSize,
                    sizeof(chunk));
            return 1;
        }

        if (chunk.dropped)
            printf("[... %llu bytes lost, ring wrapped before they were read ...]\n",
                   (unsigned long long)chunk.dropped);
        if (chunk.length > AMDHV_LOG_CHUNK_DATA) {   /* never trust a kernel-supplied length blindly */
            fprintf(stderr, "ReadLog: implausible chunk length %u (kext/tool ABI mismatch?)\n", chunk.length);
            return 1;
        }
        if (chunk.length) {
            fwrite(chunk.data, 1, chunk.length, stdout);
            fflush(stdout);
        }
        cursor = chunk.nextCursor;

        if (chunk.length == 0) {
            if (!follow)
                return 0;
            usleep(200 * 1000);
        }
    }
}

/**
 * @brief Print the kext event counters.
 *
 * @param conn Open kext connection.
 *
 * @return Zero on success, non-zero on error.
 */
static int cmd_stats(io_connect_t conn)
{
    AMDHVStats s;
    memset(&s, 0, sizeof(s));
    size_t outSize = sizeof(s);
    kern_return_t kr = IOConnectCallStructMethod(conn, kAMDHVMethodGetStats, NULL, 0, &s, &outSize);
    if (kr != KERN_SUCCESS || outSize != sizeof(s)) {
        fprintf(stderr, "GetStats failed: 0x%x (size %zu, expected %zu)\n", kr, outSize, sizeof(s));
        return 1;
    }

#define P(f) printf("  %-16s: %llu\n", #f, (unsigned long long)s.f)
    puts("AMDHV counters");
    P(probeRuns);
    P(enableCalls);
    P(enableCpusOk);
    P(enableFailures);
    P(disableCalls);
    P(sleepEvents);
    P(wakeEvents);
    P(clientOpens);
    P(clientCalls);
    P(assertFailures);
    P(selftestRuns);
    P(selftestCpusOk);
    P(logBytesTotal);
    P(logReentries);
    P(logLevel);
    P(vmCreates);
    P(vmRuns);
    P(vmExits);
    P(vmInvalidExits);
    P(vmMaps);
    P(vmMapFailures);
    P(vmUnmaps);
    P(vmProtects);
    P(vmNptFaults);
    P(vmPagesMapped);
    P(vmFpuMismatches);
    P(vmHltReinjectExtInt);
    P(vmHltShadowReturns);
    P(vmEventInjExtIntLoads);
    P(vmEventInjExtIntNew);
    P(vmEventInjLast);
    P(vmLapicMmioEoi);
    P(vmLapicMmioIcr);
    P(vmLapicMmioTmrLvt);
    P(vmLapicMmioTmrInit);
    P(vmLapicMmioTmrDiv);
    P(vmLapicMmioNpf);
    P(vmInternalContinues);
    P(vmNptGuardDrops);
    P(vmExitCpuid);
    P(vmExitMsr);
    P(vmExitIoio);
    P(vmExitHlt);
    P(vmExitIntr);
    P(vmExitVmcall);
    P(vmExitCr);
    P(vmExitOther);
#undef P
    for (unsigned b = 0; b < 64; b++) {
        if (s.vmLapicMmioBucket[b])
            printf("  vmLapicMmioBucket[%03x-%03x]: %llu\n", b * 0x40, b * 0x40 + 0x3f,
                   (unsigned long long)s.vmLapicMmioBucket[b]);
    }
    return 0;
}

/**
 * @brief Set the kernel log level through the user client.
 *
 * @param conn Open kext connection.
 * @param arg Log level string (0-5).
 *
 * @return Zero on success, non-zero on error.
 */
static int cmd_level(io_connect_t conn, const char *arg)
{
    char *end = NULL;
    unsigned long level = strtoul(arg, &end, 10);
    if (!*arg || *end || level > AMDHV_LOG_TRACE) {
        fprintf(stderr, "level must be 0..%d (none, error, warn, info, debug, trace)\n",
                AMDHV_LOG_TRACE);
        return 2;
    }

    uint64_t in = level;
    kern_return_t kr = IOConnectCallScalarMethod(conn, kAMDHVMethodSetLogLevel, &in, 1, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "SetLogLevel failed: 0x%x%s\n", kr,
                getuid() ? " (run with sudo)" : "");
        return 1;
    }
    printf("kernel log level is now %lu\n", level);
    return 0;
}

/**
 * @brief Query or change the hypervisor front-end state.
 *
 * @param conn Open kext connection.
 * @param argc Argument count.
 * @param argv Argument vector.
 *
 * @return Zero on success, non-zero on error.
 */
/* Parse a bounded decimal argument; -1 on junk, overflow, or out of range. */
static int parseBounded(const char *arg, unsigned long max, uint64_t *out)
{
    char *end = NULL;
    if (!arg || !*arg)
        return -1;
    errno = 0;
    unsigned long v = strtoul(arg, &end, 10);
    if (errno || *end || v > max)
        return -1;
    *out = v;
    return 0;
}

static int cmd_hv(io_connect_t conn, int argc, char **argv)
{
    uint64_t in[2] = { kAMDHVHvGet, 0 }, out[2] = { 0, 0 };
    if (argc > 2 && !strcmp(argv[2], "mode") && argc > 3) {
        in[0] = kAMDHVHvMode;
        if (parseBounded(argv[3], 2, &in[1])) {
            fprintf(stderr, "hv mode must be 0, 1 or 2\n");
            return 2;
        }
    } else if (argc > 2 && !strcmp(argv[2], "sysctl") && argc > 3) {
        in[0] = kAMDHVHvSysctl;
        if (parseBounded(argv[3], 1, &in[1])) {
            fprintf(stderr, "hv sysctl must be 0 or 1\n");
            return 2;
        }
    } else if (argc > 2 && !strcmp(argv[2], "tpr") && argc > 3) {
        in[0] = kAMDHVHvTpr;
        if (parseBounded(argv[3], 1, &in[1])) {
            fprintf(stderr, "hv tpr must be 0 or 1\n");
            return 2;
        }
    } else if (argc > 2 && !strcmp(argv[2], "rescan")) {
        in[0] = kAMDHVHvSvmRescan;
    } else if (argc > 2 && strcmp(argv[2], "status")) {
        fprintf(stderr, "usage: amdhv-info hv [status | mode 0|1|2 | sysctl 0|1 | tpr 0|1 | rescan]\n");
        return 2;
    }
    uint32_t outCnt = 2;
    kern_return_t kr = IOConnectCallScalarMethod(conn, kAMDHVMethodHvControl, in, 2, out, &outCnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "HvControl failed: 0x%x%s\n", kr, getuid() ? " (run with sudo)" : "");
        return 1;
    }
    if (outCnt != 2) {
        fprintf(stderr, "HvControl: expected 2 outputs, got %u\n", outCnt);
        return 1;
    }
    if (in[0] == kAMDHVHvSvmRescan)
        printf("rescan: SVM turned on for %llu more CPUs (see `amdhv-info` for the totals)\n", (unsigned long long)out[1]);
    else
    printf("hv front end: %s, mode %llu, kern.hv_support %s, TPR shadow %s\n", (out[0] & kAMDHVHvStateRegistered) ? "registered" : "not registered",
           (unsigned long long)out[1], (out[0] & kAMDHVHvStateSysctl) ? "replaced (shows 1)" : "untouched",
           (out[0] & kAMDHVHvStateTpr) ? "offered" : "not offered");
    return 0;
}

/**
 * @brief Run the SVM self-test on every usable CPU.
 *
 * @param conn Open kext connection.
 *
 * @return Zero on success, non-zero on error.
 */
static int cmd_selftest(io_connect_t conn)
{
    uint64_t out[2] = { 0, 0 };
    uint32_t outCnt = 2;
    kern_return_t kr = IOConnectCallScalarMethod(conn, kAMDHVMethodSelfTest, NULL, 0, out, &outCnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "SelfTest failed: 0x%x%s\n", kr, getuid() ? " (run with sudo)" : "");
        return 1;
    }
    if (outCnt != 2) {
        fprintf(stderr, "SelfTest: expected 2 outputs, got %u\n", outCnt);
        return 1;
    }

    if (out[1] == 0) {
        puts("selftest: SVM is not active (boot with amdhv_enable_svm=1)");
        return 1;
    }
    printf("selftest: %llu of %llu CPUs ok\n", (unsigned long long)out[0],
           (unsigned long long)out[1]);
    puts("details: amdhv-info log");
    return out[0] == out[1] ? 0 : 1;
}

/**
 * @brief Tool entry point: dispatch the command or run the probe sequence.
 *
 * @param argc Argument count.
 * @param argv Argument vector.
 *
 * @return Process exit status.
 */
int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "info";

    if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help") || !strcmp(cmd, "help")) {
        puts("usage: amdhv-info [info | log [-f] | stats | level <0-5> | selftest | hv [status | mode 0|1|2 | sysctl 0|1 | tpr 0|1 | rescan]]");
        return 0;
    }

    io_connect_t conn = connect_kext();
    if (!conn)
        return 1;
    int rc;

    if (!strcmp(cmd, "info"))
        rc = cmd_info(conn);
    else if (!strcmp(cmd, "log"))
        rc = cmd_log(conn, argc > 2 && !strcmp(argv[2], "-f"));
    else if (!strcmp(cmd, "stats"))
        rc = cmd_stats(conn);
    else if (!strcmp(cmd, "level") && argc > 2)
        rc = cmd_level(conn, argv[2]);
    else if (!strcmp(cmd, "selftest"))
        rc = cmd_selftest(conn);
    else if (!strcmp(cmd, "hv"))
        rc = cmd_hv(conn, argc, argv);
    else {
        fprintf(stderr, "unknown command '%s', try: amdhv-info help\n", cmd);
        rc = 2;
    }

    IOServiceClose(conn);
    return rc;
}
