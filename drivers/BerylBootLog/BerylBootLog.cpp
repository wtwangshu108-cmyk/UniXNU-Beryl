// SPDX-License-Identifier: BSD-2-Clause-Patent
// Append bounded XNU platform/GIC/timer checkpoints to the inherited ramoops console.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/types.h>
#include "BerylRecovery.h"
#include "BerylManualRecovery.h"
#include "BerylPsci.h"

#if !defined(BERYL_XNU_DARWIN) || !defined(BERYL_XNU_BUILD)
#error "BerylBootLog must be built with the pinned XNU version and build number"
#endif

extern "C" {
extern volatile uint32_t armdt_platform_configured;
extern volatile uint32_t armdt_platform_cpu_count;
extern volatile uint32_t armdt_platform_device_count;
extern volatile uint32_t armcpu_registered;
extern volatile uint32_t armcpu_gic_ready;
extern volatile uint64_t armcpu_timer_interrupts;
extern volatile uint32_t armcpu_boot_mpidr;
extern volatile uint32_t armcpu_cpu_init_completed;
extern volatile uint32_t armcpu_gic_diag_stage;
extern volatile uint32_t armcpu_gic_typer_probe[];
extern volatile uint32_t armcpu_gic_stride;
extern volatile uint32_t armcpu_gic_boot[];
extern volatile uint32_t armcpu_irq_id;
extern volatile uint32_t armcpu_beryl_step;
extern volatile uint64_t armcpu_beryl_val;
extern volatile uint32_t armcpu_smp_requested;
extern volatile uint32_t armcpu_smp_running;
extern volatile uint32_t armcpu_smp_step[];
extern volatile uint32_t armcpu_smp_fail[];
extern int ml_get_boot_cpu_number(void);
extern int ml_get_cpu_number(uint32_t phys_id);
extern int ml_get_max_cpu_number(void);
extern void beryl_bootstrap_log(const char *message);
extern void beryl_bootstrap_value(const char *label, unsigned long value);
static inline void beryl_bootstrap_log_end(void) {}

/* Satisfy weak-imported hooks referenced by UniXNU ArmCpu / macos-27.3 patches at static kernel link. */
void (*arm64_platform_sleep_hook)(boolean_t) = nullptr;
boolean_t (*arm64_platform_idle_enter_hook)(void *, boolean_t, boolean_t (*)(void)) = nullptr;
void (*arm64_platform_idle_resume_hook)(void *) = nullptr;
volatile uint32_t native_legacy_panel_off = 0;
volatile uint32_t native_external_display_active = 0;
volatile uint32_t sheng_system_sleeping = 0;
bool sheng_sched_has_active_gpu_render(void) { return false; }
void native_exit_trace(int, const char *, int) {}
volatile int native_gpu_addon_stage = 0;
volatile int native_owner_root_accepted = 0;
volatile dev_t native_owner_root_mount_device = static_cast<dev_t>(-1);
}

static constexpr uintptr_t kConsolePhysical = 0xAEC0F000;
static constexpr uint32_t kConsoleSignature = 0x43474244;
static constexpr uint32_t kConsoleBytes = 0x00200000;

struct RamoopsConsole {
  volatile uint32_t signature;
  volatile uint32_t start;
  volatile uint32_t size;
};

static char *appendUnsigned(char *out, char *end, uint64_t value, unsigned radix)
{
  char digits[24];
  unsigned count = 0;
  do {
    const unsigned digit = static_cast<unsigned> (value % radix);
    digits[count++] = static_cast<char> (digit < 10 ? '0' + digit : 'a' + digit - 10);
    value /= radix;
  } while (value != 0 && count < sizeof (digits));
  while (count != 0 && out < end) { *out++ = digits[--count]; }
  return out;
}

static char *appendText(char *out, char *end, const char *text)
{
  while (*text != '\0' && out < end) { *out++ = *text++; }
  return out;
}

static bool appendRamoops(IOMemoryMap *map, const char *text, size_t length)
{
  if (map == nullptr || text == nullptr) { return false; }
  uint64_t daif;
  __asm__ volatile ("mrs %0, daif\n\tmsr daifset, #3" : "=r" (daif) :: "memory");
  auto *ring = reinterpret_cast<RamoopsConsole *> (map->getVirtualAddress ());
  const uint32_t capacity = kConsoleBytes - sizeof (RamoopsConsole);
  auto *data = reinterpret_cast<volatile uint8_t *> (ring + 1);
  if (ring->signature != kConsoleSignature || ring->start >= capacity || ring->size > capacity) {
    __asm__ volatile ("msr daif, %0" :: "r" (daif) : "memory");
    return false;
  }
  for (size_t index = 0; index < length; index++) {
    const uint32_t at = ring->start;
    data[at] = static_cast<uint8_t> (text[index]);
    ring->start = at + 1 == capacity ? 0 : at + 1;
    if (ring->size < capacity) { ring->size++; }
  }
  __sync_synchronize ();
  __asm__ volatile ("msr daif, %0" :: "r" (daif) : "memory");
  return true;
}

struct RecoveryContext {
  uintptr_t rgu;
  IOMemoryMap *console;
  const char *token;
  uint32_t psciFeatures;
  uint32_t psciResult;
  uint32_t resetType;
  BerylResetMethod method = BerylResetMethod::Aee;
  bool qualification = false;
  uint32_t frequency = 0;
  uint64_t elapsedTicks = 0;
};

static bool recoveryRecord(void *, const char *, uint32_t, uint32_t);

static uint64_t recoveryTicks(void) {
  uint64_t ticks;
  __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (ticks) :: "memory");
  return ticks;
}

static __attribute__((noinline)) uint32_t recoveryRead(void *opaque, uint32_t offset)
{
  auto *context = static_cast<RecoveryContext *> (opaque);
  const uint32_t value = *reinterpret_cast<volatile uint32_t *> (context->rgu + offset);
  __asm__ volatile ("dsb sy" ::: "memory");
  return value;
}

static __attribute__((noinline)) void recoverySystemReset(void *opaque)
{
  auto *context = static_cast<RecoveryContext *> (opaque);
  if (context->method == BerylResetMethod::Off) { return; }
  if (context->method != BerylResetMethod::Cold) {
    context->psciFeatures = recoveryPsciFeatures ();
    if (!berylPsciFeatureSupported (context->psciFeatures)) {
      if (context->rgu != 0) {
        recoveryRecord (context, "features-refused", recoveryRead (context, 0x24), recoveryRead (context, 0));
      }
      return; // Never fall back to another reset method.
    }
  }
  if (context->rgu != 0 &&
      !recoveryRecord (context, "smc", recoveryRead (context, 0x24), recoveryRead (context, 0))) { return; }
  context->psciResult = context->method == BerylResetMethod::Cold ?
      recoveryPsciColdReset () : recoveryPsciReset2 (context->resetType);
}

static __attribute__((noinline)) void recoveryFence(void *)
{
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void manualWatchdogWrite(void *opaque, uint32_t offset, uint32_t value)
{
  auto *context = static_cast<RecoveryContext *> (opaque);
  *reinterpret_cast<volatile uint32_t *> (context->rgu + offset) = value;
}

static bool manualRecord(IOMemoryMap *console, const char *token, const char *stage)
{
  char line[128] = "BERYL-MANUAL: run=";
  char *at = line + sizeof ("BERYL-MANUAL: run=") - 1;
  char *end = line + sizeof (line) - 2;
  at = appendText (at, end, token);
  at = appendText (at, end, " stage=");
  at = appendText (at, end, stage);
  *at++ = '\n';
  return appendRamoops (console, line, static_cast<size_t> (at - line));
}

static __attribute__((noinline)) void waitForManualRecovery(IOMemoryMap *console, const char *token)
{
  IORegistryEntry *entry = IORegistryEntry::fromPath ("/arm-io/beryl-boot-log", gIODTPlane);
  if (entry == nullptr) { return; }
  auto *resource = OSDynamicCast (OSData, entry->getProperty ("manual-recovery-gpio"));
  uint64_t gpio[2] = {};
  if (resource != nullptr && resource->getLength () == sizeof (gpio)) {
    memcpy (gpio, resource->getBytesNoCopy (), sizeof (gpio));
  }
  entry->release ();
  if (gpio[0] != 0x1002D000 || gpio[1] != 0x1000) { return; }
  OSSharedPtr<IOMemoryDescriptor> gd (
      IOMemoryDescriptor::withPhysicalAddress (gpio[0], gpio[1], kIODirectionInOut), OSNoRetain);
  OSSharedPtr<IOMemoryDescriptor> wd (
      IOMemoryDescriptor::withPhysicalAddress (0x1C010000, 0x1000, kIODirectionInOut), OSNoRetain);
  if (!gd || !wd) { return; }
  OSSharedPtr<IOMemoryMap> gm (gd->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  OSSharedPtr<IOMemoryMap> wm (wd->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  if (!gm || !wm) { return; }
  RecoveryContext pins = {static_cast<uintptr_t> (gm->getVirtualAddress ()), console, token, 0, 0, 0};
  RecoveryContext watchdog = {static_cast<uintptr_t> (wm->getVirtualAddress ()), console, token, 0, 0, 0};
  const uint32_t mode = (recoveryRead (&pins, 0x370) >> 16) & 15;
  if (mode > 1 || (recoveryRead (&pins, 0x10) & (1U << 28)) ||
      recoveryRead (&watchdog, 0) == UINT32_MAX || (recoveryRead (&watchdog, 0) & 1)) {
    manualRecord (console, token, "state-refused");
    return;
  }
  // No timer or reset is armed during this wait. GPIO60 is sampled read-only;
  // it is the physically calibrated Volume Up input inherited from LK.
  if (!manualRecord (console, token, "waiting-for-volume-up")) { return; }
  BerylManualKey key;
  for (;;) {
    IODelay (10000);
    if (!berylManualKeySample (key, (recoveryRead (&pins, 0x210) & (1U << 28)) == 0)) { continue; }
    if (!manualRecord (console, token, "volume-up-requested-watchdog-2s")) { return; }
    recoveryFence (nullptr);
    BerylManualWdtOps ops = {&watchdog, recoveryRead, manualWatchdogWrite, recoveryFence};
    const bool armed = berylArmManualWatchdog (ops);
    manualRecord (console, token, armed ? "watchdog-armed-2s" : "watchdog-refused");
    recoveryFence (nullptr);
    // Do not reload or retry. Keep Volume Down held to select LK fastboot.
    for (;;) { __asm__ volatile ("wfe"); }
  }
}

static bool recoveryRecord(void *opaque, const char *stage, uint32_t marker, uint32_t mode)
{
  auto *context = static_cast<RecoveryContext *> (opaque);
  char line[384] = "BERYL-RESET: run=";
  char *at = line + sizeof ("BERYL-RESET: run=") - 1;
  char *end = line + sizeof (line) - 2;
  at = appendText (at, end, context->token);
  at = appendText (at, end, " method=");
  at = appendText (at, end, berylResetLogMethod (context->method));
  at = appendText (at, end, " stage=");
  at = appendText (at, end, stage);
  at = appendText (at, end, " marker=0x");
  at = appendUnsigned (at, end, marker, 16);
  at = appendText (at, end, " mode=0x");
  at = appendUnsigned (at, end, mode, 16);
  if (context->qualification) {
    at = appendText (at, end, " qualification=1 delay_ms=5000 elapsed_ticks=");
    at = appendUnsigned (at, end, context->elapsedTicks, 10);
    at = appendText (at, end, " freq=");
    at = appendUnsigned (at, end, context->frequency, 10);
    at = appendText (at, end, " type=0x");
    at = appendUnsigned (at, end, context->resetType, 16);
  }
  if (stage[0] == 'r') {
    at = appendText (at, end, " features=0x");
    at = appendUnsigned (at, end, context->psciFeatures, 16);
    at = appendText (at, end, " result=0x");
    at = appendUnsigned (at, end, context->psciResult, 16);
  }
  *at++ = '\n';
  return appendRamoops (context->console, line, static_cast<size_t> (at - line));
}

static BerylRecoveryContract decodeRecoveryContract(const void *resource, const void *reboot)
{
  // Copy whole objects. XNU's fortified memcpy rejects a multi-field copy
  // through &contract.base or &contract.offset as a subobject overflow.
  uint64_t resourceValues[2];
  uint32_t rebootValues[3];
  memcpy (resourceValues, resource, sizeof (resourceValues));
  memcpy (rebootValues, reboot, sizeof (rebootValues));
  return {resourceValues[0], resourceValues[1], rebootValues[0], rebootValues[1], rebootValues[2]};
}

static __attribute__((noinline)) void recoverToFastboot(IOMemoryMap *console, const char *token,
    BerylResetMethod method = BerylResetMethod::Aee, bool qualification = false)
{
  IORegistryEntry *entry = IORegistryEntry::fromPath ("/arm-io/beryl-boot-log", gIODTPlane);
  if (entry == nullptr || console == nullptr) {
    if (entry != nullptr) { entry->release (); }
    return;
  }
  auto *resource = OSDynamicCast (OSData, entry->getProperty ("recovery-rgu"));
  auto *reboot = OSDynamicCast (OSData, entry->getProperty ("recovery-reboot-mode"));
  auto *aee = OSDynamicCast (OSData, entry->getProperty ("recovery-aee-reset-type"));
  uint32_t resetType = 0;
  if (aee != nullptr && aee->getLength () == sizeof (resetType)) {
    memcpy (&resetType, aee->getBytesNoCopy (), sizeof (resetType));
  }
  BerylRecoveryContract contract = {};
  if (resource != nullptr && resource->getLength () == 2 * sizeof (uint64_t) &&
      reboot != nullptr && reboot->getLength () == 3 * sizeof (uint32_t)) {
    contract = decodeRecoveryContract (resource->getBytesNoCopy (), reboot->getBytesNoCopy ());
  }
  entry->release ();
  if (!berylRecoveryContractValid (contract) || method == BerylResetMethod::Off ||
      (method == BerylResetMethod::Aee && resetType != 0x80000201U)) { return; }
  if (method != BerylResetMethod::Aee) { resetType = 0; }
  OSSharedPtr<IOMemoryDescriptor> descriptor (
      IOMemoryDescriptor::withPhysicalAddress (contract.base, contract.size, kIODirectionInOut), OSNoRetain);
  if (!descriptor) { return; }
  OSSharedPtr<IOMemoryMap> mapping (descriptor->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  if (!mapping) { return; }
  RecoveryContext context = {static_cast<uintptr_t> (mapping->getVirtualAddress ()), console, token,
                             UINT32_MAX, UINT32_MAX, resetType};
  context.method = method;
  context.qualification = qualification;
  BerylRecoveryOps ops = {&context, recoveryRead, recoveryFence, recoveryRecord, recoverySystemReset};
  if (qualification) {
    uint64_t frequency;
    __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (frequency));
    context.frequency = static_cast<uint32_t> (frequency);
    if (frequency != 13000000 ||
        !recoveryRecord (&context, "wait", recoveryRead (&context, 0x24), recoveryRead (&context, 0))) { return; }
    const uint64_t start = recoveryTicks ();
    for (unsigned attempts = 0; attempts < 6000; ++attempts) {
      IODelay (1000);
      context.elapsedTicks = recoveryTicks () - start;
      if (berylQualifiedDelayComplete (context.frequency, context.elapsedTicks)) { break; }
    }
    if (!berylQualifiedDelayComplete (context.frequency, context.elapsedTicks)) {
      recoveryRecord (&context, "delay-refused", recoveryRead (&context, 0x24), recoveryRead (&context, 0));
      return;
    }
  } else { IODelay (1000000); }
  if (berylIssueSystemReset (ops, qualification)) {
    // Keep a bounded observation interval and persist an unexpected return.
    IODelay (100000);
    recoveryRecord (&context, "returned", recoveryRead (&context, 0x24), recoveryRead (&context, 0));
    recoveryFence (&context);
  }
}

#include "BerylFbConsole.h"

static BerylFbConsole gFbConsole;

static inline int32_t berylPsciSmc(uint32_t fn, uint64_t a1)
{
  register uint64_t x0 __asm__("x0") = fn;
  register uint64_t x1 __asm__("x1") = a1;
  register uint64_t x2 __asm__("x2") = 0;
  register uint64_t x3 __asm__("x3") = 0;
  __asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
                    : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                        "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
  return static_cast<int32_t> (x0);
}

static void recordArm64eAndPsciProbe(IOMemoryMap *console)
{
  uint64_t curEl = 0, isar1 = 0, isar2 = 0, mmfr0 = 0;
  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (curEl));
  __asm__ volatile ("mrs %0, s3_0_c0_c6_1" : "=r" (isar1)); // ID_AA64ISAR1_EL1
  __asm__ volatile ("mrs %0, s3_0_c0_c6_2" : "=r" (isar2)); // ID_AA64ISAR2_EL1
  __asm__ volatile ("mrs %0, ID_AA64MMFR0_EL1" : "=r" (mmfr0));
  const uint32_t apa = static_cast<uint32_t> ((isar1 >> 4) & 0xf);
  const uint32_t api = static_cast<uint32_t> ((isar1 >> 8) & 0xf);
  const uint32_t gpa = static_cast<uint32_t> ((isar1 >> 24) & 0xf);
  const uint32_t gpi = static_cast<uint32_t> ((isar1 >> 28) & 0xf);
  const uint32_t apa3 = static_cast<uint32_t> ((isar2 >> 12) & 0xf);
  const uint32_t gpa3 = static_cast<uint32_t> ((isar2 >> 8) & 0xf);
  const bool hasAddrPac = (apa != 0 || api != 0 || apa3 != 0);
  const bool hasGenPac = (gpa != 0 || gpi != 0 || gpa3 != 0);
  const int32_t psciVer = berylPsciSmc (0x84000000U, 0);
  const int32_t cpuOnFeat = berylPsciSmc (0x8400000AU, 0xC4000003U);
  const int32_t cpuSuspFeat = berylPsciSmc (0x8400000AU, 0xC4000001U);

  // Flush the pre-PAC line before touching any PAC key register or instruction,
  // so a hypothetical EL2 trap still leaves exact feature IDs in ramoops.
  char pre[256] = "BERYL-ARM64E: el=";
  char *at = pre + sizeof ("BERYL-ARM64E: el=") - 1;
  char *end = pre + sizeof (pre) - 2;
  at = appendUnsigned (at, end, (curEl >> 2) & 3, 10);
  at = appendText (at, end, " isar1=0x");
  at = appendUnsigned (at, end, isar1, 16);
  at = appendText (at, end, " isar2=0x");
  at = appendUnsigned (at, end, isar2, 16);
  at = appendText (at, end, " mmfr0=0x");
  at = appendUnsigned (at, end, mmfr0, 16);
  at = appendText (at, end, " addr_pac=");
  at = appendUnsigned (at, end, hasAddrPac ? 1 : 0, 10);
  at = appendText (at, end, " gen_pac=");
  at = appendUnsigned (at, end, hasGenPac ? 1 : 0, 10);
  at = appendText (at, end, " psci=0x");
  at = appendUnsigned (at, end, static_cast<uint32_t> (psciVer), 16);
  at = appendText (at, end, " cpu_on_feat=");
  at = appendUnsigned (at, end, static_cast<uint64_t> (static_cast<int64_t> (cpuOnFeat)) & 0xffffffffULL, 16);
  at = appendText (at, end, " cpu_susp_feat=");
  at = appendUnsigned (at, end, static_cast<uint64_t> (static_cast<int64_t> (cpuSuspFeat)) & 0xffffffffULL, 16);
  *at++ = '\n';
  const size_t preLen = static_cast<size_t> (at - pre);
  *at = '\0';
  appendRamoops (console, pre, preLen);
  gFbConsole.writeLine (pre, (hasAddrPac && hasGenPac) ? BerylFbConsole::kCyan : BerylFbConsole::kRed);

  if (!hasAddrPac || !hasGenPac || ((curEl >> 2) & 3) != 1) { return; }

  // Test all 5 PAC key pairs + PACIA/AUTIA only when SCTLR_EL1.EnIA is off (arm64 probe).
  // When running an arm64e kernel, PAC is already live — do not disturb active keys!
  uint64_t savedSctlr = 0;
  __asm__ volatile ("mrs %0, sctlr_el1" : "=r" (savedSctlr));
  const bool eniaActive = (savedSctlr & (1ULL << 31)) != 0;
  if (eniaActive) {
    char live[160] = "BERYL-ARM64E: enia_already_active=1 sctlr=0x";
    at = live + sizeof ("BERYL-ARM64E: enia_already_active=1 sctlr=0x") - 1;
    end = live + sizeof (live) - 2;
    at = appendUnsigned (at, end, savedSctlr, 16);
    at = appendText (at, end, " arm64e=ACTIVE\n");
    const size_t lLen = static_cast<size_t> (at - live);
    *at = '\0';
    appendRamoops (console, live, lLen);
    gFbConsole.writeLine (live, BerylFbConsole::kGreen);
    return;
  }

  uint64_t daif = 0;
  __asm__ volatile ("mrs %0, daif\n\tmsr daifset, #3" : "=r" (daif) :: "memory");
  const uint64_t pat = 0x13579BDF2468ACE0ULL;
  bool keysOk = true;
#define BERYL_KEY_PROBE(lo, hi, idx) do { \
    uint64_t o0, o1, r0, r1; \
    __asm__ volatile ("mrs %0, " lo : "=r" (o0)); \
    __asm__ volatile ("mrs %0, " hi : "=r" (o1)); \
    __asm__ volatile ("msr " lo ", %0\n\tmsr " hi ", %1\n\tisb" :: "r" (pat ^ (idx)), "r" (pat ^ ((idx)+1)) : "memory"); \
    __asm__ volatile ("mrs %0, " lo : "=r" (r0)); \
    __asm__ volatile ("mrs %0, " hi : "=r" (r1)); \
    __asm__ volatile ("msr " lo ", %0\n\tmsr " hi ", %1\n\tisb" :: "r" (o0), "r" (o1) : "memory"); \
    if (r0 != (pat ^ (idx)) || r1 != (pat ^ ((idx)+1))) { keysOk = false; } \
  } while (0)
  BERYL_KEY_PROBE ("s3_0_c2_c1_0", "s3_0_c2_c1_1", 0);
  BERYL_KEY_PROBE ("s3_0_c2_c1_2", "s3_0_c2_c1_3", 2);
  BERYL_KEY_PROBE ("s3_0_c2_c2_0", "s3_0_c2_c2_1", 4);
  BERYL_KEY_PROBE ("s3_0_c2_c2_2", "s3_0_c2_c2_3", 6);
  BERYL_KEY_PROBE ("s3_0_c2_c3_0", "s3_0_c2_c3_1", 8);
#undef BERYL_KEY_PROBE

  uint64_t savedLo = 0, savedHi = 0;
  __asm__ volatile ("mrs %0, s3_0_c2_c1_0\n\tmrs %1, s3_0_c2_c1_1" : "=r" (savedLo), "=r" (savedHi));
  __asm__ volatile ("msr s3_0_c2_c1_0, %0\n\tmsr s3_0_c2_c1_1, %1\n\tmsr sctlr_el1, %2\n\tisb"
                    :: "r" (0x0123456789ABCDEFULL), "r" (0xFEDCBA9876543210ULL),
                       "r" (savedSctlr | (1ULL << 31)) : "memory");
  register uint64_t ptr __asm__("x0") = 0xFFFFFFF007004000ULL;
  register uint64_t ctx __asm__("x1") = 0x12345678ULL;
  uint64_t signedPtr = 0, authPtr = 0;
  __asm__ volatile (".inst 0xdac10020" : "+r" (ptr) : "r" (ctx)); // pacia x0, x1
  signedPtr = ptr;
  __asm__ volatile (".inst 0xdac11020" : "+r" (ptr) : "r" (ctx)); // autia x0, x1
  authPtr = ptr;
  __asm__ volatile ("msr sctlr_el1, %0\n\tmsr s3_0_c2_c1_0, %1\n\tmsr s3_0_c2_c1_1, %2\n\tisb"
                    :: "r" (savedSctlr), "r" (savedLo), "r" (savedHi) : "memory");
  __asm__ volatile ("msr daif, %0" :: "r" (daif) : "memory");

  const bool paciaOk = (signedPtr != 0xFFFFFFF007004000ULL) && (authPtr == 0xFFFFFFF007004000ULL);
  char res[224] = "BERYL-ARM64E: keys_rw=";
  at = res + sizeof ("BERYL-ARM64E: keys_rw=") - 1;
  end = res + sizeof (res) - 2;
  at = appendUnsigned (at, end, keysOk ? 1 : 0, 10);
  at = appendText (at, end, " pacia_ok=");
  at = appendUnsigned (at, end, paciaOk ? 1 : 0, 10);
  at = appendText (at, end, " signed=0x");
  at = appendUnsigned (at, end, signedPtr, 16);
  at = appendText (at, end, " auth=0x");
  at = appendUnsigned (at, end, authPtr, 16);
  at = appendText (at, end, (keysOk && paciaOk) ? " arm64e=READY" : " arm64e=FAIL");
  *at++ = '\n';
  const size_t resLen = static_cast<size_t> (at - res);
  *at = '\0';
  appendRamoops (console, res, resLen);
  gFbConsole.writeLine (res, (keysOk && paciaOk) ? BerylFbConsole::kGreen : BerylFbConsole::kRed);
}

#include "BerylPid1Service.h"

class BerylBootLog : public IOService {
  OSDeclareDefaultStructors (BerylBootLog)
  OSSharedPtr<IOMemoryMap> mConsole;
  unsigned mPid1Mode = 0;
  unsigned mAutoFastboot = 0;
  bool mQualification = false;
  BerylResetMethod mResetMethod = BerylResetMethod::Off;

  static bool allReady (void)
  {
    return armdt_platform_configured != 0 && armcpu_registered != 0 &&
           armcpu_gic_ready != 0 && armcpu_timer_interrupts != 0;
  }

  static void waitTicksMs (uint32_t ms, bool stopWhenReady)
  {
    uint64_t frq = 0, t0 = 0, t1 = 0;
    __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (frq));
    const uint64_t target = ((frq >= 1000ULL) ? (frq / 1000ULL) : 13000ULL) * ms;
    __asm__ volatile ("mrs %0, cntpct_el0" : "=r" (t0));
    const uint32_t maxSpins = ms > 1000 ? 120000000U : 30000000U;
    for (uint32_t k = 0; k < maxSpins; k++) {
      __asm__ volatile ("mrs %0, cntpct_el0" : "=r" (t1));
      if ((t1 - t0) >= target) { break; }
      if (stopWhenReady && allReady ()) { break; }
    }
  }

  static void emitDiagRow (const char *tag, uint32_t color)
  {
    uint64_t pct = 0;
    __asm__ volatile ("mrs %0, cntpct_el0" : "=r" (pct));
    char dline[224] = {};
    char *p = dline;
    char *pe = dline + sizeof (dline) - 2;
    p = appendText (p, pe, "DIAG ");
    p = appendText (p, pe, tag);
    p = appendText (p, pe, " plat=");
    p = appendUnsigned (p, pe, armdt_platform_configured, 10);
    p = appendText (p, pe, " reg=");
    p = appendUnsigned (p, pe, armcpu_registered, 10);
    p = appendText (p, pe, " gic=");
    p = appendUnsigned (p, pe, armcpu_gic_ready, 10);
    p = appendText (p, pe, " tmr=");
    p = appendUnsigned (p, pe, armcpu_timer_interrupts, 10);
    p = appendText (p, pe, " bmp=");
    p = appendUnsigned (p, pe, armcpu_boot_mpidr, 16);
    p = appendText (p, pe, " t0=");
    p = appendUnsigned (p, pe, armcpu_gic_typer_probe[0], 16);
    p = appendText (p, pe, " t1=");
    p = appendUnsigned (p, pe, armcpu_gic_typer_probe[1], 16);
    p = appendText (p, pe, " cn=");
    p = appendUnsigned (p, pe, armdt_platform_cpu_count, 10);
    p = appendText (p, pe, " dn=");
    p = appendUnsigned (p, pe, armdt_platform_device_count, 10);
    p = appendText (p, pe, " ac=");
    p = appendUnsigned (p, pe, armcpu_beryl_step, 16);
    p = appendText (p, pe, " av=0x");
    p = appendUnsigned (p, pe, armcpu_beryl_val, 16);
    if (p < pe) { *p++ = '\n'; }
    *p = '\0';
    beryl_bootstrap_log (dline);
    gFbConsole.writeLine (dline, color);
  }

  static void threadEntry (void *arg, wait_result_t)
  {
    auto *self = static_cast<BerylBootLog *> (arg);
    self->runCheckpoints ();
    self->release ();
  }

  void runCheckpoints (void)
  {
    for (unsigned slice = 0; slice < 8 && !allReady (); slice++) {
      thread_block (THREAD_CONTINUE_NULL);
      waitTicksMs (500, true);
      thread_block (THREAD_CONTINUE_NULL);
      const char *tags[8] = {"T0", "T1", "T2", "T3", "T4", "T5", "T6", "T7"};
      emitDiagRow (tags[slice], BerylFbConsole::kCyan);
      gFbConsole.setProgress (6 + slice * 2, 30);
    }
    uint64_t mpidr;
    unsigned bootArg = 0;
    char runToken[33] = {};
    __asm__ volatile ("mrs %0, mpidr_el1" : "=r" (mpidr));
    PE_parse_boot_argn ("beryl-earlyboot", &bootArg, sizeof (bootArg));
    const bool tokenPresent = PE_parse_boot_argn ("beryl-run", runToken, sizeof (runToken));
    bool tokenValid = tokenPresent && runToken[32] == '\0';
    for (unsigned index = 0; tokenValid && index < 32; index++) {
      const char digit = runToken[index];
      tokenValid = (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
    }
    const bool passed = tokenValid && bootArg == 1 && armdt_platform_configured == 1 && armcpu_registered >= 1 &&
                        armcpu_gic_ready == 1 && armcpu_timer_interrupts != 0 &&
                        (mpidr & 0xff00ffffffULL) == 0;
    char line[224] = "BERYL-XNU: darwin=" BERYL_XNU_DARWIN " build=" BERYL_XNU_BUILD " run=";
    char *at = line + sizeof ("BERYL-XNU: darwin=" BERYL_XNU_DARWIN " build=" BERYL_XNU_BUILD " run=") - 1;
    char *end = line + sizeof (line) - 2;
    at = appendText (at, end, tokenValid ? runToken : "invalid");
    at = appendText (at, end, " bootarg=");
    at = appendUnsigned (at, end, bootArg, 10);
    at = appendText (at, end, " registered=");
    at = appendUnsigned (at, end, armcpu_registered, 10);
    at = appendText (at, end, " platform=");
    at = appendUnsigned (at, end, armdt_platform_configured, 10);
    at = appendText (at, end, " gic=");
    at = appendUnsigned (at, end, armcpu_gic_ready, 10);
    at = appendText (at, end, " timer=");
    at = appendUnsigned (at, end, armcpu_timer_interrupts, 10);
    at = appendText (at, end, " mpidr=0x");
    at = appendUnsigned (at, end, mpidr, 16);
    at = appendText (at, end, passed ? " checkpoint=PASS" : " checkpoint=FAIL");
    if (at < end) { *at++ = '\n'; }
    const size_t length = static_cast<size_t> (at - line);
    const bool checkpointSaved = appendRamoops (mConsole.get (), line, length);
    line[length] = '\0';
    gFbConsole.writeLine (line, passed ? BerylFbConsole::kGreen : BerylFbConsole::kRed);
    if (!passed) {
      char xline[224] = {};
      char *xp = xline;
      char *xpe = xline + sizeof (xline) - 2;
      xp = appendText (xp, xpe, "EXTRA bootcpu=");
      xp = appendUnsigned (xp, xpe, static_cast<uint32_t> (ml_get_boot_cpu_number ()), 10);
      xp = appendText (xp, xpe, " cpu0=");
      xp = appendUnsigned (xp, xpe, static_cast<uint32_t> (ml_get_cpu_number (0)), 10);
      xp = appendText (xp, xpe, " maxcpu=");
      xp = appendUnsigned (xp, xpe, static_cast<uint32_t> (ml_get_max_cpu_number ()), 10);
      xp = appendText (xp, xpe, " gst=");
      xp = appendUnsigned (xp, xpe, armcpu_gic_diag_stage, 10);
      xp = appendText (xp, xpe, " str=");
      xp = appendUnsigned (xp, xpe, armcpu_gic_stride, 16);
      xp = appendText (xp, xpe, " cinit=");
      xp = appendUnsigned (xp, xpe, armcpu_cpu_init_completed, 10);
      xp = appendText (xp, xpe, " gb=");
      xp = appendUnsigned (xp, xpe, armcpu_gic_boot[0], 16);
      xp = appendText (xp, xpe, "/");
      xp = appendUnsigned (xp, xpe, armcpu_gic_boot[1], 16);
      xp = appendText (xp, xpe, "/");
      xp = appendUnsigned (xp, xpe, armcpu_gic_boot[2], 16);
      xp = appendText (xp, xpe, " smp=");
      xp = appendUnsigned (xp, xpe, armcpu_smp_requested, 10);
      xp = appendText (xp, xpe, "/");
      xp = appendUnsigned (xp, xpe, armcpu_smp_running, 10);
      xp = appendText (xp, xpe, "/");
      xp = appendUnsigned (xp, xpe, armcpu_smp_step[1], 10);
      xp = appendText (xp, xpe, "/");
      xp = appendUnsigned (xp, xpe, armcpu_smp_fail[1], 10);
      if (xp < xpe) { *xp++ = '\n'; }
      *xp = '\0';
      beryl_bootstrap_log (xline);
      gFbConsole.writeLine (xline, BerylFbConsole::kWhite);
    }
    gFbConsole.setProgress (passed ? 26 : 22, 30);
    IOLog ("%s", line);
    if (checkpointSaved) { recordArm64eAndPsciProbe (mConsole.get ()); }
    registerService ();
    if (mPid1Mode == 1) {
      if (!passed || !checkpointSaved || !pid1Initialize (mConsole.get (), runToken, false)) { return; }
      beryl_bootstrap_log("BERYL:DL continuing to RAM root and PID1; recovery watchdog disabled\n");
      return;
    }
    if (mQualification) {
      if (passed && checkpointSaved && mResetMethod != BerylResetMethod::Off) {
        recoverToFastboot (mConsole.get (), runToken, mResetMethod, true);
      }
      for (;;) { __asm__ volatile ("wfe"); }
    }
    if (passed && checkpointSaved && mAutoFastboot == 1) {
      gFbConsole.writeLine ("PASS! Returning to Android in 3s via recovery reset...", BerylFbConsole::kGreen);
      gFbConsole.setProgress (30, 30);
      waitTicksMs (3000, false);
      recoverToFastboot (mConsole.get (), runToken);
    }
    if (passed && checkpointSaved && mAutoFastboot == 0) { waitForManualRecovery (mConsole.get (), runToken); }
  }
public:
  bool start (IOService *provider) override
  {
    // Beryl exposes one boot CPU only. Closing the locally IRQ/FIQ-masked early
    // writer here hands ownership over before this service accesses the ring.
    beryl_bootstrap_log("BERYL:DL IOKit persistent logger entered; mapping console\n");
    if (!IOService::start (provider)) { return false; }
    unsigned pid1Mode = 0, offline = 0, autoFastboot = 0;
    char resetArgument[16] = {};
    BerylResetMethod resetMethod = BerylResetMethod::Off;
    unsigned resetDelay = 0;
    const bool qualification = PE_parse_boot_argn ("beryl-reset-method", resetArgument, sizeof (resetArgument));
    PE_parse_boot_argn ("beryl-reset-delay", &resetDelay, sizeof (resetDelay));
    PE_parse_boot_argn ("beryl-pid1", &pid1Mode, sizeof (pid1Mode));
    PE_parse_boot_argn ("beryl-pid1-qemu", &offline, sizeof (offline));
    PE_parse_boot_argn ("beryl-auto-fastboot", &autoFastboot, sizeof (autoFastboot));
    if (qualification && (resetArgument[15] != 0 || !berylParseResetMethod (resetArgument, resetMethod) ||
                         autoFastboot != 0 || pid1Mode != 0 || offline != 0 || resetDelay != 5)) { return false; }
    if (pid1Mode > 1 || offline > 1 || (pid1Mode == 1 && autoFastboot != 0)) { return false; }
    if (offline == 1) {
      // This backend has no hardware MMIO or persistence claim. Both explicit
      // opt-in and the synthetic fixture's exact DT model are required.
      if (pid1Mode != 1) { return false; }
      IORegistryEntry *root = IORegistryEntry::fromPath ("/", gIODTPlane);
      auto *model = root == nullptr ? nullptr : OSDynamicCast (OSData, root->getProperty ("model"));
      const bool synthetic = model != nullptr && model->getLength () == sizeof ("qemu-entry-fixture") &&
          memcmp (model->getBytesNoCopy (), "qemu-entry-fixture", sizeof ("qemu-entry-fixture")) == 0;
      if (root != nullptr) { root->release (); }
      char token[33] = {};
      if (!synthetic || !PE_parse_boot_argn ("beryl-run", token, sizeof (token)) || token[32] != '\0') { return false; }
      for (unsigned i = 0; i < 32; i++) {
        if (!((token[i] >= '0' && token[i] <= '9') || (token[i] >= 'a' && token[i] <= 'f'))) { return false; }
      }
      if (!pid1Initialize (nullptr, token, true)) { return false; }
      registerService ();
      return true;
    }
    OSSharedPtr<IOMemoryDescriptor> descriptor (
        IOMemoryDescriptor::withPhysicalAddress (kConsolePhysical, kConsoleBytes, kIODirectionInOut), OSNoRetain);
    if (descriptor) {
      mConsole = OSSharedPtr<IOMemoryMap> (
          descriptor->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    }
    if (!mConsole) {
      beryl_bootstrap_log("BERYL:DL console mapping failed; early sink retained\n");
      return false;
    }
    if (pid1Mode == 1) {
      beryl_bootstrap_log("BERYL:DL console mapped; retaining single-CPU early sink for PID1\n");
    } else {
      beryl_bootstrap_log("BERYL:DL console mapped; early sink ending\n");
      beryl_bootstrap_log_end();
    }
    mPid1Mode = pid1Mode;
    mAutoFastboot = autoFastboot;
    mQualification = qualification;
    mResetMethod = resetMethod;
    if (gFbConsole.initializeFromDT (BERYL_XNU_DARWIN, BERYL_XNU_BUILD)) {
      gFbConsole.writeLine ("Ramoops console mapped; checking platform/GIC/timer (no blocking IODelay)...", BerylFbConsole::kCyan);
      gFbConsole.setProgress (4, 30);
    }
    emitDiagRow ("S0", BerylFbConsole::kWhite);
    if (!allReady ()) {
      waitTicksMs (250, true);
      emitDiagRow ("S1", BerylFbConsole::kCyan);
      char xline[224] = {};
      char *xp = xline;
      char *xpe = xline + sizeof (xline) - 2;
      xp = appendText (xp, xpe, "EXTRA bootcpu=");
      xp = appendUnsigned (xp, xpe, static_cast<uint32_t> (ml_get_boot_cpu_number ()), 10);
      xp = appendText (xp, xpe, " cpu0=");
      xp = appendUnsigned (xp, xpe, static_cast<uint32_t> (ml_get_cpu_number (0)), 10);
      xp = appendText (xp, xpe, " maxcpu=");
      xp = appendUnsigned (xp, xpe, static_cast<uint32_t> (ml_get_max_cpu_number ()), 10);
      xp = appendText (xp, xpe, " gst=");
      xp = appendUnsigned (xp, xpe, armcpu_gic_diag_stage, 10);
      xp = appendText (xp, xpe, " str=");
      xp = appendUnsigned (xp, xpe, armcpu_gic_stride, 16);
      xp = appendText (xp, xpe, " cinit=");
      xp = appendUnsigned (xp, xpe, armcpu_cpu_init_completed, 10);
      xp = appendText (xp, xpe, " gb=");
      xp = appendUnsigned (xp, xpe, armcpu_gic_boot[0], 16);
      xp = appendText (xp, xpe, "/");
      xp = appendUnsigned (xp, xpe, armcpu_gic_boot[1], 16);
      xp = appendText (xp, xpe, "/");
      xp = appendUnsigned (xp, xpe, armcpu_gic_boot[2], 16);
      if (xp < xpe) { *xp++ = '\n'; }
      *xp = '\0';
      beryl_bootstrap_log (xline);
      gFbConsole.writeLine (xline, BerylFbConsole::kWhite);
      gFbConsole.setProgress (10, 30);
    }
    if (!allReady ()) {
      gFbConsole.writeLine ("DIAG ASYNC: releasing IOKit matching thread so ArmCpu::start() can run...", BerylFbConsole::kCyan);
      retain ();
      thread_t worker = THREAD_NULL;
      if (kernel_thread_start (&BerylBootLog::threadEntry, this, &worker) == KERN_SUCCESS) {
        thread_deallocate (worker);
        return true;
      }
      release ();
      gFbConsole.writeLine ("DIAG ASYNC failed; running inline...", BerylFbConsole::kRed);
    }
    runCheckpoints ();
    return true;
  }
};

OSDefineMetaClassAndStructors (BerylBootLog, IOService)
