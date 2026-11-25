#include "common.h"
#include "dprintf.h"
#include "init.h"
#include "hdd.h"
#include <errno.h>
#include <fcntl.h>
#include <iopcontrol.h>
#include <iopheap.h>
#include <kernel.h>
#include <libcdvd.h>
#include <libpwroff.h>
#include <loadfile.h>
#include <ps2sdkapi.h>
#include <sbv_patches.h>
#include <sifrpc.h>
#include <stdio.h>
#include <unistd.h>
#define NEWLIB_PORT_AWARE
#include <fileXio_rpc.h>
#include <fileio.h>
#include <hdd-ioctl.h>

// Number of attempts initModules() will wait for hdd0 before returning
#define DELAY_ATTEMPTS 60
// Number of attempts to load ps2hdd_osd after ata_bd (handles slow SATA/GameStar bridges)
#define HDD_LOAD_ATTEMPTS 5

#ifdef MBR_DEBUG_SCREEN
#define DBG_SCR(fmt, ...) msg(fmt, ##__VA_ARGS__)
#else
#define DBG_SCR(fmt, ...) do {} while (0)
#endif

// Macros for loading embedded IOP modules
#define IRX_DEFINE(mod)                                                                                                                              \
  extern unsigned char mod##_irx[] __attribute__((aligned(16)));                                                                                     \
  extern uint32_t size_##mod##_irx

#define IRX_LOAD(mod, argLen, argStr, canFail)                                                                                                       \
  ret = SifExecModuleBuffer(mod##_irx, size_##mod##_irx, argLen, argStr, &iopret);                                                                   \
  DBG_SCR("IRX: %s -> ret=%d iop=%d\n", #mod, ret, iopret);                                                                                          \
  if (!canFail) {                                                                                                                                    \
    if (ret < 0)                                                                                                                                     \
      return -1;                                                                                                                                     \
    if (iopret == 1)                                                                                                                                 \
      return -1;                                                                                                                                     \
  }

IRX_DEFINE(iomanX);
IRX_DEFINE(secrsif);
IRX_DEFINE(fileXio);
IRX_DEFINE(ps2dev9);
IRX_DEFINE(bdm);
IRX_DEFINE(bdmfs_fatfs);
IRX_DEFINE(ata_bd);
IRX_DEFINE(ps2hdd_osd);
IRX_DEFINE(ps2fs);
IRX_DEFINE(subfile);
IRX_DEFINE(poweroff);

// ps2hdd module arguments. Up to 4 descriptors, 20 buffers
static char ps2hddArguments[] = "-o"
                                "\0"
                                "4"
                                "\0"
                                "-n"
                                "\0"
                                "20";
// ps2fs module arguments. Up to 2 mounts, 10 descriptors, 40 buffers
char ps2fsArguments[] = "-m"
                        "\0"
                        "2"
                        "\0"
                        "-o"
                        "\0"
                        "10"
                        "\0"
                        "-n"
                        "\0"
                        "40";

// Used to prevent patching FileIO twice
static int reinit = 0;

// Loads IOP modules
int initModules(TargetDevice device) {
  DBG_SCR("IOP: SifIopReset...\n");
  sceSifInitRpc(0);
  while (!SifIopReset("", 0)) {
  };
  while (!SifIopSync()) {
  };
  DBG_SCR("IOP: SifIopSync OK\n");

  sceSifInitRpc(0);

  // Apply patches required to load executables from EE RAM
  sbv_patch_enable_lmb();
  sbv_patch_disable_prefix_check();
  if (!reinit) {
    sbv_patch_fileio();
    reinit = 1;
  }

  int ret = 0;
  int iopret = 0;
  IRX_LOAD(iomanX, 0, NULL, 0)
  IRX_LOAD(fileXio, 0, NULL, 0)
  IRX_LOAD(secrsif, 0, NULL, 0)
  IRX_LOAD(ps2dev9, 0, NULL, 0)
  if ((device == Target_Default) || (device == Target_XFROM)) {
    // Load XFROM modules
    SifLoadModule("rom0:PFLASH", 0, NULL);
    SifLoadModule("rom0:PXFROMMAN", 0, NULL);
  }
  if ((device == Target_Default) || (device == Target_HDD)) {
    // BDM + APA modules
    IRX_LOAD(bdm, 0, NULL, 0)
    IRX_LOAD(bdmfs_fatfs, 0, NULL, 0)
    IRX_LOAD(ata_bd, 0, NULL, 0)
    sleep(1); // Delay to prevent ps2hdd module from hanging
    for (int attempt = 1; attempt <= HDD_LOAD_ATTEMPTS; attempt++) {
      ret = SifExecModuleBuffer(ps2hdd_osd_irx, size_ps2hdd_osd_irx, sizeof(ps2hddArguments), ps2hddArguments, &iopret);
      DPRINTF("ps2hdd_osd attempt %d/%d: ret=%d iopret=%d\n", attempt, HDD_LOAD_ATTEMPTS, ret, iopret);
      DBG_SCR("IRX: ps2hdd_osd try %d/%d -> ret=%d iop=%d\n", attempt, HDD_LOAD_ATTEMPTS, ret, iopret);
      if (ret >= 0 && iopret != 1)
        break;
      if (attempt == HDD_LOAD_ATTEMPTS)
        return -1;
      sleep(2);
    }
    IRX_LOAD(ps2fs, sizeof(ps2fsArguments), ps2fsArguments, 0)
    // subfile: device used to load ELFs from the partition attribute area like the Sony MBR does.
    // Must be loaded after iomanX
    IRX_LOAD(subfile, 0, NULL, 1)
  }
  // SIO2 device modules
  if ((ret = SifLoadModule("rom0:SIO2MAN", 0, NULL)) < 0) {
    DBG_SCR("ROM: SIO2MAN failed ret=%d\n", ret);
    return ret;
  }
  if ((ret = SifLoadModule("rom0:MCMAN", 0, NULL)) < 0) {
    DBG_SCR("ROM: MCMAN failed ret=%d\n", ret);
    return ret;
  }
  if ((ret = SifLoadModule("rom0:MCSERV", 0, NULL)) < 0) {
    DBG_SCR("ROM: MCSERV failed ret=%d\n", ret);
    return ret;
  }
  if ((ret = SifLoadModule("rom0:PADMAN", 0, NULL)) < 0) {
    DBG_SCR("ROM: PADMAN failed ret=%d\n", ret);
    return ret;
  }
  // rom1 module
  SifLoadModule("rom0:ADDDRV", 0, NULL); // Can fail on earlier systems

  fileXioInit();
#ifdef MBR_DEBUG_SCREEN
  int dev9Model = fileXioDevctl("dev9x:", DDIOC_MODEL, NULL, 0, NULL, 0);
  msg("DEV9 model=0x%x\n", dev9Model);
#endif
  if ((device == Target_Default) || (device == Target_HDD)) {
    // Wait for IOP to initialize device drivers
    for (int attempts = 0; attempts < DELAY_ATTEMPTS; attempts++) {
      ret = open("hdd0:", O_RDONLY | O_DIRECTORY);
      if (ret >= 0) {
        DBG_SCR("hdd0: ready (attempt %d)\n", attempts + 1);
        close(ret);
        return 0;
      }
      if (attempts == 0 || ((attempts + 1) % 5) == 0)
        DBG_SCR("Wait hdd0: %d/%d (err=%d)\n", attempts + 1, DELAY_ATTEMPTS, errno);

      sleep(1);
    }
    DBG_SCR("hdd0: timeout after %d attempts\n", DELAY_ATTEMPTS);
  }
  return -1;
}

// Flushes the HDD, powers off DEV9 and turns the console off.
// Used by the "PowerOff" argument (PSBBN power menu); needs initModules() to be called first
void powerOffPS2() {
  fileXioDevctl("hdd0:", HDIOC_FLUSH, NULL, 0, NULL, 0);
  shutdownDEV9();
  sceCdInit(SCECdINoD);
  SifExecModuleBuffer(poweroff_irx, size_poweroff_irx, 0, NULL, NULL);
  poweroffShutdown();
  SleepThread();
}
