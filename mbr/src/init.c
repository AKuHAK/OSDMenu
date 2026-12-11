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
#include <string.h>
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
#ifdef MBR_VHDD
IRX_DEFINE(atad_vhdd);
#ifdef MBR_VHDD_MMCE
IRX_DEFINE(mmceman);
#endif
#ifdef MBR_VHDD_USB
IRX_DEFINE(usbd_mini);
IRX_DEFINE(usbmass_bd_mini);
#endif
#ifdef MBR_VHDD_MX4SIO
IRX_DEFINE(mx4sio_bd_mini);
#endif
#endif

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

#ifdef MBR_VHDD
#define USB_WAIT_ATTEMPTS 5

char vhddActiveUri[128];

static int tryAtadVhddUri(const char *uri) {
  int iopret = 0;
  int ret = SifExecModuleBuffer(atad_vhdd_irx, size_atad_vhdd_irx, (int)strlen(uri) + 1, (char *)uri, &iopret);
  DPRINTF("VHDD: atad_vhdd(%s) -> ret=%d iopret=%d\n", uri, ret, iopret);
  DBG_SCR("VHDD: %s -> ret=%d iop=%d\n", uri, ret, iopret);
  if (ret < 0 || iopret == 1)
    return -1;
  strncpy(vhddActiveUri, uri, sizeof(vhddActiveUri) - 1);
  return 0;
}

static int tryVhddMMCE(const char *explicitUri, int *mmceLoaded) {
#ifdef MBR_VHDD_MMCE
  if (!*mmceLoaded) {
    int iopret = 0;
    int ret = SifExecModuleBuffer(mmceman_irx, size_mmceman_irx, 0, NULL, &iopret);
    DBG_SCR("IRX: mmceman -> ret=%d iop=%d\n", ret, iopret);
    if (ret < 0 || iopret == 1)
      return -1;
    *mmceLoaded = 1;
  }
  if (explicitUri != NULL)
    return tryAtadVhddUri(explicitUri);
  if (tryAtadVhddUri("mmce0:/PSBBN/psbbn.img") == 0)
    return 0;
  return tryAtadVhddUri("mmce1:/PSBBN/psbbn.img");
#else
  (void)explicitUri;
  (void)mmceLoaded;
  return -1;
#endif
}

static int tryVhddUSB(const char *explicitUri, int *usbLoaded) {
#ifdef MBR_VHDD_USB
  if (!*usbLoaded) {
    int iopret = 0;
    int ret = SifExecModuleBuffer(usbd_mini_irx, size_usbd_mini_irx, 0, NULL, &iopret);
    DBG_SCR("IRX: usbd_mini -> ret=%d iop=%d\n", ret, iopret);
    if (ret < 0 || iopret == 1)
      return -1;
    ret = SifExecModuleBuffer(usbmass_bd_mini_irx, size_usbmass_bd_mini_irx, 0, NULL, &iopret);
    DBG_SCR("IRX: usbmass_bd_mini -> ret=%d iop=%d\n", ret, iopret);
    if (ret < 0 || iopret == 1)
      return -1;
    *usbLoaded = 1;
  }

  char probeRoot[16] = "mass0:";
  if (explicitUri != NULL) {
    if (!strncmp(explicitUri, "usb", 3) && (explicitUri[3] == ':' || (explicitUri[3] >= '0' && explicitUri[3] <= '9' && explicitUri[4] == ':'))) {
      probeRoot[4] = (explicitUri[3] == ':') ? '0' : explicitUri[3];
    } else {
      const char *colon = strchr(explicitUri, ':');
      if (colon != NULL && (size_t)(colon - explicitUri + 1) < sizeof(probeRoot)) {
        size_t len = (size_t)(colon - explicitUri + 1);
        memcpy(probeRoot, explicitUri, len);
        probeRoot[len] = '\0';
      }
    }
  }

  int mounted = 0;
  for (int i = 0; i < USB_WAIT_ATTEMPTS; i++) {
    int fd = open(probeRoot, O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
      close(fd);
      mounted = 1;
      break;
    }
    DBG_SCR("VHDD: wait %s %d/%d\n", probeRoot, i + 1, USB_WAIT_ATTEMPTS);
    sleep(1);
  }
  if (!mounted)
    return -1;

  return tryAtadVhddUri(explicitUri != NULL ? explicitUri : "usb0:/PSBBN/psbbn.img");
#else
  (void)explicitUri;
  (void)usbLoaded;
  return -1;
#endif
}

// Waits up to USB_WAIT_ATTEMPTS seconds for a BDM device such as "mass0:" to appear
static int waitBdmRoot(const char *root) {
  for (int i = 0; i < USB_WAIT_ATTEMPTS; i++) {
    int fd = open(root, O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
      close(fd);
      return 0;
    }
    DBG_SCR("VHDD: wait %s %d/%d\n", root, i + 1, USB_WAIT_ATTEMPTS);
    sleep(1);
  }
  return -1;
}

// MX4SIO (SD card adapter in memory card slot 2): only for an explicit "mx4sio:/..." image, never probed, since
// mmceman (MMCE probing) drives the same SIO2 port. USB drivers are not loaded with it, so the card is "mass0:".
static int tryVhddMX4SIO(const char *uri) {
#ifdef MBR_VHDD_MX4SIO
  int iopret = 0;
  int ret = SifExecModuleBuffer(mx4sio_bd_mini_irx, size_mx4sio_bd_mini_irx, 0, NULL, &iopret);
  DBG_SCR("IRX: mx4sio_bd_mini -> ret=%d iop=%d\n", ret, iopret);
  if (ret < 0 || iopret == 1)
    return -1;
  if (waitBdmRoot("mass0:") < 0)
    return -1;

  static char path[128];
  const char *colon = strchr(uri, ':');
  const char *rest = colon ? colon + 1 : uri;
  snprintf(path, sizeof(path), "mass0:%s%s", rest[0] == '/' ? "" : "/", rest);
  if (tryAtadVhddUri(path) < 0)
    return -1;
  // Keep ReNavi's name: startVhddLoader() picks BB_MX4SIO.ELF by it
  strncpy(vhddActiveUri, uri, sizeof(vhddActiveUri) - 1);
  return 0;
#else
  (void)uri;
  return -1;
#endif
}

static int loadVirtualHDD(const char *uri, VhddHint hint) {
  int mmceLoaded = 0;
  int usbLoaded = 0;

  if (uri != NULL) {
    if (!strncmp(uri, "mx4sio", 6))
      return tryVhddMX4SIO(uri);
    if (!strncmp(uri, "mmce", 4))
      return tryVhddMMCE(uri, &mmceLoaded);
    if (!strncmp(uri, "usb", 3) || !strncmp(uri, "mass", 4))
      return tryVhddUSB(uri, &usbLoaded);
    return tryAtadVhddUri(uri);
  }

  if (hint == VhddHint_USB) {
    if (tryVhddUSB(NULL, &usbLoaded) == 0)
      return 0;
    return tryVhddMMCE(NULL, &mmceLoaded);
  }

  if (tryVhddMMCE(NULL, &mmceLoaded) == 0)
    return 0;
  return tryVhddUSB(NULL, &usbLoaded);
}
#endif

// Loads IOP modules
static int initModulesInternal(TargetDevice device, const char *vhddUri, VhddHint hint, int skipPhysicalAta);

int initModules(TargetDevice device) { return initModulesWithVhdd(device, NULL, VhddHint_Auto); }

int initModulesWithVhdd(TargetDevice device, const char *vhddUri, VhddHint hint) {
  return initModulesInternal(device, vhddUri, hint, 0);
}

static int initModulesInternal(TargetDevice device, const char *vhddUri, VhddHint hint, int skipPhysicalAta) {
#ifndef MBR_VHDD
  (void)vhddUri;
  (void)hint;
  (void)skipPhysicalAta;
#endif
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
  IRX_LOAD(ps2dev9, 0, NULL, 1)
  if ((device == Target_Default) || (device == Target_XFROM)) {
    // Load XFROM modules
    SifLoadModule("rom0:PFLASH", 0, NULL);
    SifLoadModule("rom0:PXFROMMAN", 0, NULL);
  }
  // SIO2 device modules (loaded before VHDD so MMCE/fileXio work during HDD fallback)
  // An MX4SIO image: mx4sio_bd shares SIO2 with the memory card and pad drivers only through its sio2man hook, which
  // needs sio2man v1.2+ (rom0:XSIO2MAN; rom0:SIO2MAN is v1.1). So load the X modules then, and no PADMAN: the
  // libpad of the MBR talks to rom0:PADMAN only, and with -vhdd= (from bn) the MBR never reads the pad.
  int xsio = 0;
#ifdef MBR_VHDD_MX4SIO
  xsio = (vhddUri != NULL) && !strncmp(vhddUri, "mx4sio", 6);
#endif
  if (xsio && (ret = SifLoadModule("rom0:XSIO2MAN", 0, NULL)) >= 0) {
    if ((ret = SifLoadModule("rom0:XMCMAN", 0, NULL)) >= 0)
      ret = SifLoadModule("rom0:XMCSERV", 0, NULL);
    DBG_SCR("ROM: X modules for MX4SIO ret=%d\n", ret);
  } else {
    if (xsio)
      DBG_SCR("ROM: no XSIO2MAN (%d), MX4SIO not locked against MCMAN\n", ret);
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
    if (!xsio && (ret = SifLoadModule("rom0:PADMAN", 0, NULL)) < 0) {
      DBG_SCR("ROM: PADMAN failed ret=%d\n", ret);
      return ret;
    }
  }
  // rom1 module
  SifLoadModule("rom0:ADDDRV", 0, NULL); // Can fail on earlier systems

  fileXioInit();
#ifdef MBR_DEBUG_SCREEN
  int dev9Model = fileXioDevctl("dev9x:", DDIOC_MODEL, NULL, 0, NULL, 0);
  msg("DEV9 model=0x%x\n", dev9Model);
#endif

  if ((device == Target_Default) || (device == Target_HDD)) {
    // BDM + APA modules
    IRX_LOAD(bdm, 0, NULL, 0)
    IRX_LOAD(bdmfs_fatfs, 0, NULL, 0)

    int hddReady = 0;
    int useVhdd = 0;
    if (!skipPhysicalAta && vhddUri == NULL) {
      ret = SifExecModuleBuffer(ata_bd_irx, size_ata_bd_irx, 0, NULL, &iopret);
      DBG_SCR("IRX: ata_bd -> ret=%d iop=%d\n", ret, iopret);
      if (ret >= 0 && iopret != 1) {
        hddReady = 1;
        sleep(1); // Delay to prevent ps2hdd module from hanging
      }
    }
    if (!hddReady) {
#ifdef MBR_VHDD
      if (loadVirtualHDD(vhddUri, hint) == 0) {
        hddReady = 1;
        useVhdd = 1;
      }
#endif
    }
    if (!hddReady)
      return -1;

    int maxAttempts = useVhdd ? 1 : HDD_LOAD_ATTEMPTS;
    for (int attempt = 1; attempt <= maxAttempts; attempt++) {
      ret = SifExecModuleBuffer(ps2hdd_osd_irx, size_ps2hdd_osd_irx, sizeof(ps2hddArguments), ps2hddArguments, &iopret);
      DPRINTF("ps2hdd_osd attempt %d/%d: ret=%d iopret=%d\n", attempt, maxAttempts, ret, iopret);
      DBG_SCR("IRX: ps2hdd_osd try %d/%d -> ret=%d iop=%d\n", attempt, maxAttempts, ret, iopret);
      if (ret >= 0 && iopret != 1)
        break;
      if (attempt == maxAttempts) {
#ifdef MBR_VHDD
        if (!useVhdd && !skipPhysicalAta) {
          DBG_SCR("VHDD: ps2hdd failed on ATA, retry on VHDD...\n");
          return initModulesInternal(device, vhddUri, hint, 1);
        }
#endif
        return -1;
      }
      sleep(2);
    }
    IRX_LOAD(ps2fs, sizeof(ps2fsArguments), ps2fsArguments, 0)
    // subfile: device used to load ELFs from the partition attribute area like the Sony MBR does.
    // Must be loaded after iomanX
    IRX_LOAD(subfile, 0, NULL, 1)

    int hddStat = fileXioDevctl("hdd0:", HDIOC_STATUS, NULL, 0, NULL, 0);
    DBG_SCR("hdd0: status=%d\n", hddStat);
#ifdef MBR_VHDD
    if (!useVhdd && !skipPhysicalAta && hddStat != 0) {
      DBG_SCR("VHDD: no physical HDD (stat=%d), rebooting IOP...\n", hddStat);
      return initModulesInternal(device, vhddUri, hint, 1);
    }
#endif

    // Wait for IOP to initialize device drivers
    int waitLimit = (!useVhdd && !skipPhysicalAta) ? 5 : DELAY_ATTEMPTS;
    for (int attempts = 0; attempts < waitLimit; attempts++) {
      ret = open("hdd0:", O_RDONLY | O_DIRECTORY);
      if (ret >= 0) {
        DBG_SCR("hdd0: ready (attempt %d)\n", attempts + 1);
        close(ret);
        return 0;
      }
      if (attempts == 0 || ((attempts + 1) % 5) == 0)
        DBG_SCR("Wait hdd0: %d/%d (err=%d)\n", attempts + 1, waitLimit, errno);

      sleep(1);
    }
    DBG_SCR("hdd0: timeout after %d attempts\n", waitLimit);
#ifdef MBR_VHDD
    if (!useVhdd && !skipPhysicalAta) {
      DBG_SCR("VHDD: hdd0 open timeout, rebooting IOP...\n");
      return initModulesInternal(device, vhddUri, hint, 1);
    }
#endif
    return -1;
  }
  return 0;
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
