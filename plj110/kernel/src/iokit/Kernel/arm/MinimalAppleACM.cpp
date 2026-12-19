/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACM.cpp — Minimal software AppleCredentialManager IOKit driver
 * for PLJ110 PLJ110 XNU (ARM64 without Apple SEP hardware), adapted from
 * TongHuaQWQ/MinimalAppleACM.
 *
 * SAFETY:
 *   - Controlled by boot-arg `acm`:
 *       0: disabled (no service attached/registered)
 *       1: isolated node name "MinimalAppleACM"
 *       2: audit-only "AppleCredentialManager" (all commands Fail-Closed)
 *       3: minimal protocol "AppleCredentialManager" (PLJ110 default when omitted)
 *   - Fail-closed: never blindly approves unverified security commands.
 *   - XNU 8796 descriptor ABI: writes structureOutputDescriptorSize on OOL
 *     output descriptors and propagates prepare/write/complete errors.
 */
#include <pexpert/arm64/board_config.h>

#if defined(PLJ110)

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "MinimalAppleACM.h"
#include "MinimalAppleACMAbi.h"
#include "MinimalAppleACMRegistry.h"

extern "C" int plj110_early_is(void);

extern "C" {
volatile int32_t minimal_appleacm_stats[8] = {0};
}

class AppleCredentialManager;

class AppleCredentialManagerUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleCredentialManagerUserClient)

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;

private:
    AppleCredentialManager *fOwner;
    task_t                  fTask;
};

class AppleCredentialManager : public IOService {
    OSDeclareDefaultStructors(AppleCredentialManager)

public:
    bool init(OSDictionary *dictionary = nullptr) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;

    IOReturn performCommand(const void *inBuf,
                            size_t inSize,
                            void *outBuf,
                            size_t *inOutSize,
                            uint32_t ioFlags);
    void publishAuditProperties(void);
    uint64_t queryDoubleClick(void);
    uint64_t getLoggingLevel(void);
    void setPublishMode(uint32_t mode) { fMode = mode; }

private:
    IOLock             *fLock;
    MinimalACMRegistry *fRegistry;
    uint32_t            fMode;
};

OSDefineMetaClassAndStructors(AppleCredentialManager, IOService)
OSDefineMetaClassAndStructors(AppleCredentialManagerUserClient, IOUserClient)

static AppleCredentialManager *gMinimalAcmInstance = nullptr;

/* ---------------- AppleCredentialManager ---------------- */

bool AppleCredentialManager::init(OSDictionary *dictionary) {
    if (!IOService::init(dictionary)) return false;
    fLock = IOLockAlloc();
    if (!fLock) return false;
    fRegistry = static_cast<MinimalACMRegistry *>(IOMallocData(sizeof(MinimalACMRegistry)));
    if (!fRegistry) {
        IOLockFree(fLock);
        fLock = nullptr;
        return false;
    }
    fMode = 1;
    minimal_acm_registry_init(fRegistry);
    return true;
}

bool AppleCredentialManager::start(IOService *provider) {
    if (!IOService::start(provider)) return false;

    setProperty(kIOUserClientClassKey, "AppleCredentialManagerUserClient");
    setProperty("MinimalACMMode", fMode, 32);
    setProperty("MinimalACMVersion", "0.9.1-hardened-plj110");
    setProperty("MinimalACMAudit", "");
    setProperty("MinimalACMStats", "cmds=0 unique=0 ctx=0 clients=0 dbl=0 loglvl=0");

    if (fMode >= 2) {
        setName("AppleCredentialManager");
    } else {
        setName("MinimalAppleACM");
    }

    registerService();
    IOLog("MinimalACM: AppleCredentialManager started (mode=%u)\n", (unsigned)fMode);
    return true;
}

void AppleCredentialManager::stop(IOService *provider) {
    if (fRegistry) {
        IOLog("MinimalACM: AppleCredentialManager stopping (cmds=%u unique=%u dbl=%u loglvl=%u)\n",
              (unsigned)fRegistry->totalPerformCommands,
              (unsigned)fRegistry->auditUniqueCount,
              (unsigned)fRegistry->totalDoubleClicks,
              (unsigned)fRegistry->totalLogLevelQueries);
    }
    IOService::stop(provider);
}

void AppleCredentialManager::free(void) {
    if (fRegistry) {
        IOFreeData(fRegistry, sizeof(MinimalACMRegistry));
        fRegistry = nullptr;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOService::free();
}

void AppleCredentialManager::publishAuditProperties(void) {
    if (!fRegistry || !fLock) return;
    char auditBuf[2048];
    char statsBuf[128];

    IOLockLock(fLock);
    minimal_acm_registry_format_audit(fRegistry, auditBuf, sizeof(auditBuf));
    snprintf(statsBuf, sizeof(statsBuf),
             "cmds=%u unique=%u ctx=%u clients=%d dbl=%u loglvl=%u",
             (unsigned)fRegistry->totalPerformCommands,
             (unsigned)fRegistry->auditUniqueCount,
             (unsigned)minimal_acm_context_active_count(fRegistry),
             (int)minimal_appleacm_stats[2],
             (unsigned)fRegistry->totalDoubleClicks,
             (unsigned)fRegistry->totalLogLevelQueries);
    IOLockUnlock(fLock);

    setProperty("MinimalACMAudit", auditBuf);
    setProperty("MinimalACMStats", statsBuf);
}

IOReturn AppleCredentialManager::performCommand(const void *inBuf,
                                                size_t inSize,
                                                void *outBuf,
                                                size_t *inOutSize,
                                                uint32_t ioFlags) {
    if (!fRegistry || !fLock) return kIOReturnNotReady;
    MinimalACMCommandHeader hdr;
    bool shouldLog = false;
    bool isNewEntry = false;
    uint32_t hitCount = 0;
    const size_t reqOutSize = inOutSize ? *inOutSize : 0;

    IOLockLock(fLock);
    int32_t acmRc = minimal_acm_registry_perform_command(
        fRegistry, fMode, inBuf, inSize, outBuf, inOutSize, ioFlags,
        &hdr, &shouldLog, &hitCount, &isNewEntry);
    minimal_appleacm_stats[3] = (int32_t)fRegistry->totalPerformCommands;
    minimal_appleacm_stats[6] = (int32_t)fRegistry->auditUniqueCount;
    const uint32_t totalCmds = fRegistry->totalPerformCommands;
    IOLockUnlock(fLock);

    if (isNewEntry || (totalCmds % 16u) == 0u) {
        publishAuditProperties();
    }

    if (shouldLog) {
        const uint8_t *b = static_cast<const uint8_t *>(inBuf);
        char hex[73];
        size_t n = inSize < 24 ? inSize : 24;
        static const char kHex[] = "0123456789abcdef";
        for (size_t i = 0; i < n; ++i) {
            hex[i * 3 + 0] = kHex[b[i] >> 4];
            hex[i * 3 + 1] = kHex[b[i] & 0xf];
            hex[i * 3 + 2] = (i + 1 < n) ? ' ' : '\0';
        }
        if (n == 0) hex[0] = '\0';
        IOLog("MinimalACM: AUDIT cmd=0x%02x ver=0x%08x in=%u out=%u flg=%u rc=%d hits=%u hex=[%s]\n",
              (unsigned)hdr.command, (unsigned)hdr.version,
              (unsigned)inSize, (unsigned)reqOutSize, (unsigned)ioFlags,
              (int)acmRc, (unsigned)hitCount, hex);
    }

    if (acmRc == kMinimalACMStatusSuccess) {
        return kIOReturnSuccess;
    }
    if (hdr.command == kMinimalACMCmdGetEnvVar && acmRc == kMinimalACMStatusVariableUnset) {
        // Return the ACM status without synthesizing a value or a policy decision.
        return static_cast<IOReturn>(kMinimalACMStatusVariableUnset);
    }
    if (acmRc == kMinimalACMStatusNotFound) {
        return kIOReturnNotFound;
    }
    if (acmRc == kMinimalACMStatusNoMemory) {
        return kIOReturnNoMemory;
    }
    if (acmRc == kMinimalACMStatusInvalidParam) {
        return kIOReturnBadArgument;
    }
    return kIOReturnUnsupported;
}

uint64_t AppleCredentialManager::queryDoubleClick(void) {
    if (!fRegistry || !fLock) return 0;
    IOLockLock(fLock);
    uint64_t val = minimal_acm_registry_query_double_click(fRegistry);
    minimal_appleacm_stats[4] = (int32_t)fRegistry->totalDoubleClicks;
    IOLockUnlock(fLock);
    return val;
}

uint64_t AppleCredentialManager::getLoggingLevel(void) {
    if (!fRegistry || !fLock) return 0;
    IOLockLock(fLock);
    uint64_t val = minimal_acm_registry_get_logging_level(fRegistry);
    minimal_appleacm_stats[5] = (int32_t)fRegistry->totalLogLevelQueries;
    IOLockUnlock(fLock);
    return val;
}

/* ---------------- AppleCredentialManagerUserClient ---------------- */

bool AppleCredentialManagerUserClient::initWithTask(task_t owningTask, void *securityID,
                                                    UInt32 type, OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    fTask = owningTask;
    fOwner = nullptr;
    static unsigned openLogs = 0;
    if (openLogs < 8) {
        ++openLogs;
        IOLog("MinimalACM: client open #%u type=%u\n", openLogs, (unsigned)type);
    }
    return true;
}

bool AppleCredentialManagerUserClient::start(IOService *provider) {
    if (!IOUserClient::start(provider)) return false;
    fOwner = OSDynamicCast(AppleCredentialManager, provider);
    if (!fOwner) return false;
    minimal_appleacm_stats[2] = minimal_appleacm_stats[2] + 1;
    return true;
}

void AppleCredentialManagerUserClient::stop(IOService *provider) {
    fOwner = nullptr;
    IOService::stop(provider);
}

IOReturn AppleCredentialManagerUserClient::clientClose(void) {
    terminate();
    return kIOReturnSuccess;
}

IOReturn AppleCredentialManagerUserClient::externalMethod(uint32_t selector,
                                                          IOExternalMethodArguments *arguments,
                                                          IOExternalMethodDispatch *dispatch,
                                                          OSObject *target,
                                                          void *reference) {
    (void)dispatch;
    (void)target;
    (void)reference;

    if (!fOwner || !arguments) return kIOReturnNotAttached;

    switch (selector) {
    case kMinimalACMSelectorPerformCommand: {
        uint32_t ioFlags = 0;
        const void *inPtr = nullptr;
        void *tmpIn = nullptr;
        size_t inSize = 0;

        if (arguments->structureInput && arguments->structureInputSize > 0) {
            inPtr = arguments->structureInput;
            inSize = arguments->structureInputSize;
        } else if (arguments->structureInputDescriptor) {
            ioFlags |= kMinimalACMFlagInDescriptor;
            IOByteCount descLen = arguments->structureInputDescriptor->getLength();
            if (descLen < MINIMAL_ACM_MIN_COMMAND_SIZE || descLen > MINIMAL_ACM_MAX_COMMAND_SIZE) {
                return kIOReturnBadArgument;
            }
            inSize = (size_t)descLen;
            tmpIn = IOMallocData(inSize);
            if (!tmpIn) return kIOReturnNoMemory;
            IOReturn prepKr = arguments->structureInputDescriptor->prepare(kIODirectionOut);
            if (prepKr != kIOReturnSuccess) {
                IOFreeData(tmpIn, inSize);
                return prepKr;
            }
            IOByteCount got = arguments->structureInputDescriptor->readBytes(0, tmpIn, inSize);
            IOReturn compKr = arguments->structureInputDescriptor->complete(kIODirectionOut);
            if (got != inSize) {
                IOFreeData(tmpIn, inSize);
                return kIOReturnVMError;
            }
            if (compKr != kIOReturnSuccess) {
                IOFreeData(tmpIn, inSize);
                return compKr;
            }
            inPtr = tmpIn;
        } else {
            return kIOReturnBadArgument;
        }

        if (inSize < MINIMAL_ACM_MIN_COMMAND_SIZE) {
            if (tmpIn) IOFreeData(tmpIn, inSize);
            return kIOReturnBadArgument;
        }

        void *outPtr = nullptr;
        void *tmpOut = nullptr;
        size_t outCap = 0;
        size_t outSize = 0;
        if (arguments->structureOutput && arguments->structureOutputSize > 0) {
            outPtr = arguments->structureOutput;
            outCap = arguments->structureOutputSize;
            outSize = outCap;
        } else if (arguments->structureOutputDescriptor) {
            ioFlags |= kMinimalACMFlagOutDescriptor;
            IOByteCount descLen = arguments->structureOutputDescriptor->getLength();
            if (descLen > 0) {
                outCap = (size_t)(descLen > MINIMAL_ACM_MAX_COMMAND_SIZE
                                      ? MINIMAL_ACM_MAX_COMMAND_SIZE
                                      : descLen);
                tmpOut = IOMallocZeroData(outCap);
                if (!tmpOut) {
                    if (tmpIn) IOFreeData(tmpIn, inSize);
                    return kIOReturnNoMemory;
                }
                outPtr = tmpOut;
                outSize = outCap;
            }
        }

        IOReturn kr = fOwner->performCommand(inPtr, inSize, outPtr, &outSize, ioFlags);

        if (tmpOut) {
            if (kr == kIOReturnSuccess && outSize > 0 && arguments->structureOutputDescriptor) {
                IOReturn prepKr = arguments->structureOutputDescriptor->prepare(kIODirectionIn);
                if (prepKr == kIOReturnSuccess) {
                    IOByteCount written = arguments->structureOutputDescriptor->writeBytes(0, tmpOut, outSize);
                    IOReturn compKr = arguments->structureOutputDescriptor->complete(kIODirectionIn);
                    if (written != outSize) {
                        kr = kIOReturnUnderrun;
                    } else if (compKr != kIOReturnSuccess) {
                        kr = compKr;
                    }
                } else {
                    kr = prepKr;
                }
            }
            arguments->structureOutputDescriptorSize = (kr == kIOReturnSuccess) ? (uint32_t)outSize : 0u;
            IOFreeData(tmpOut, outCap);
        } else if (arguments->structureOutput) {
            arguments->structureOutputSize = (kr == kIOReturnSuccess) ? (uint32_t)outSize : 0u;
        } else if (arguments->structureOutputDescriptor) {
            arguments->structureOutputDescriptorSize = 0u;
        }

        if (tmpIn) IOFreeData(tmpIn, inSize);
        return kr;
    }

    case kMinimalACMSelectorDoubleClick:
        if (!arguments->scalarOutput || arguments->scalarOutputCount < 1) {
            return kIOReturnBadArgument;
        }
        arguments->scalarOutput[0] = fOwner->queryDoubleClick();
        arguments->scalarOutputCount = 1;
        return kIOReturnSuccess;

    case kMinimalACMSelectorGetLoggingLevel:
        if (!arguments->scalarOutput || arguments->scalarOutputCount < 1) {
            return kIOReturnBadArgument;
        }
        arguments->scalarOutput[0] = fOwner->getLoggingLevel();
        arguments->scalarOutputCount = 1;
        return kIOReturnSuccess;

    default:
        return kIOReturnUnsupported;
    }
}

/* ---------------- C Boot Entry Point ---------------- */

static void minimal_appleacm_start(unsigned mode) {
    if (gMinimalAcmInstance) {
        return;
    }

    AppleCredentialManager *svc = OSTypeAlloc(AppleCredentialManager);
    if (!svc || !svc->init()) {
        OSSafeReleaseNULL(svc);
        minimal_appleacm_stats[0] = -12;
        IOLog("MinimalACM: AppleCredentialManager::init failed\n");
        return;
    }
    svc->setPublishMode(mode);

    IOService *root = IOService::getPlatform();
    if (!root || !svc->attach(root) || !svc->start(root)) {
        if (root) svc->detach(root);
        OSSafeReleaseNULL(svc);
        minimal_appleacm_stats[0] = -13;
        IOLog("MinimalACM: AppleCredentialManager attach/start failed\n");
        return;
    }

    gMinimalAcmInstance = svc;
    minimal_appleacm_stats[0] = 1;
}

extern "C" void minimal_applesep_probe(void);
extern "C" void minimal_appleacm_probe(void) {
    if (minimal_appleacm_stats[0] != 0) {
        return;
    }
    unsigned mode = plj110_early_is() ? 3u : 0u;
    (void)PE_parse_boot_argn("acm", &mode, sizeof(mode));
    minimal_appleacm_stats[1] = (int32_t)mode;
    if (mode == 0u) {
        return;
    }
    minimal_appleacm_start(mode);
    /* MinimalAppleSEP companion vault: default-on via its own probe. */
    minimal_applesep_probe();
}

#endif /* defined(PLJ110) */
