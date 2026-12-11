#include "common.h"
#include "config.h"
#include "crypto.h"
#include "defaults.h"
#include "dprintf.h"
#include "errno.h"
#include "game_id.h"
#include "hdd.h"
#include "init.h"
#include "libsecr.h"
#include "loader.h"
#include "psxinit.h"
#include <debug.h>
#include <fcntl.h>
#include <kernel.h>
#include <ps2sdkapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int isScreenInited = 0;

// Returns >=0 if file exists
int checkFile(char *path) {
  DPRINTF("Checking %s\n", path);
  int res = open(path, O_RDONLY);
  if (res < 0)
    return res;

  close(res);
  return res;
}

// Checks both memory cards for a file in path
// If the path starts with mc?, replaces the '? with the memory card number
int checkMCPath(char *path) {
  // Run executable from the memory card
  // Make sure the file exists
  if (path[2] == '?') {
    path[2] = '0';
    if (checkFile(path) >= 0)
      return 0;

    path[2] = '1';
  }

  if (checkFile(path) < 0)
    return -ENOENT;

  return 0;
}

// Checks whether the file exists
int checkPFSPath(char *path) {
  // Mount the partition
  if (mountPFS(path))
    return -ENODEV;

  // Extract the PFS path
  char *pfsPath = strstr(path, ":pfs:");
  if (pfsPath) {
    pfsPath = pfsPath + 5;
  } else {
    char *pathSep = strchr(path, '/');
    if (pathSep)
      pfsPath = pathSep;
  }
  if (!pfsPath) {
    umountPFS();
    return -EINVAL;
  }

  char *filePath = malloc(6 + strlen(pfsPath));
  sprintf(filePath, "pfs0:%s", pfsPath);

  // Make sure the path exists
  int res = checkFile(filePath);
  umountPFS();
  free(filePath);

  if (res < 0)
    return -ENOENT;

  return 0;
}

void initScreen() {
  if (isScreenInited)
    return;

  init_scr();
  scr_setCursor(0);
  scr_printf(".\n\n\n\n"); // To avoid messages being hidden by overscan
  isScreenInited = 1;
}

// Displays the message on the screen
void msg(const char *str, ...) {
  va_list args;
  va_start(args, str);

  initScreen();

  scr_vprintf(str, args);

  va_end(args);
}

// Displays the fatal error message on the screen
void fatalMsg(char *msg) {
  // Display the error message
  initScreen();
  scr_printf("\t\nFatal error:\n\t%s\n", msg);

  // Delay
  sleep(10);
}

int executeELF(LoadOptions *opts) {
  if (settings.isPSX) {
    // Switch PSX into PS2 mode
    switchPSX();
    if (!strncmp(opts->argv[0], "xfrom", 4))
      initModules(Target_XFROM);
    else
      initModules(Target_HDD);
  }
  return loadELF(opts);
}

// Starts HOSDMenu or HDD-OSD.
// Assumes the system partition is already mounted and argv has space for the additional -mbrboot argument.
// Will unmount the partition.
int startHOSDSYS(int argc, char *argv[]) {
  char *hosdsysPath = NULL;
  if (checkFile("pfs0:" HOSDSYS_PFS_PATH_1) >= 0)
    hosdsysPath = SYSTEM_PARTITION ":pfs:" HOSDSYS_PFS_PATH_1;
  else if (checkFile("pfs0:" HOSDSYS_PFS_PATH_2) >= 0)
    hosdsysPath = SYSTEM_PARTITION ":pfs:" HOSDSYS_PFS_PATH_2;

  umountPFS();

  if (!hosdsysPath)
    return -ENOENT;

  argv[0] = hosdsysPath;

  if (!mountPFS(HOSD_SYS_PARTITION)) {
    int res = checkFile("pfs0:" HOSD_PFS_PATH);
    umountPFS();
    if (res >= 0) {
      // Boot HOSDMenu
      argv[0] = HOSD_SYS_PARTITION ":pfs:" HOSD_PFS_PATH;

      if (!settings.isPSX) {
        argv[argc] = strdup("-mbrboot");
        argc++;
      }

      LoadOptions opts = {
          .dev9ShutdownType = ShutdownType_None,
          .argc = argc,
          .argv = argv,
      };
#ifdef MBR_DEBUG_SCREEN
      msg("startHOSDSYS: %s\n", opts.argv[0]);
      sleep(2);
#endif
      executeELF(&opts);
      return -ENOENT;
    }
  }

  // Boot HOSDSYS
  if (settings.flags & (FLAG_ENABLE_GAMEID | FLAG_APP_GAMEID))
    gsDisplayGameID("Browser 2.0");

  LoadOptions opts = {
      .argc = argc,
      .argv = argv,
  };
#ifdef MBR_DEBUG_SCREEN
  msg("startHOSDSYS: %s\n", opts.argv[0]);
  sleep(2);
#endif
  executeELF(&opts);
  return -ENOENT;
}

// Starts XOSD.
// Assumes the system partition is already mounted.
// Will unmount the partition on success.
#define XOSDMAIN_ELF_MEM_ADDR 0x1000000
int startXOSD(int argc, char *argv[]) {
  int fd = open("pfs0:" XOSD_PFS_PATH, O_RDONLY);
  if (fd < 0)
    return -ENOENT;

  int size = lseek(fd, 0, SEEK_END);
  if (size < 0) {
    close(fd);
    return -ENOENT;
  }
  lseek(fd, 0, SEEK_SET);

  char *dst = (void *)XOSDMAIN_ELF_MEM_ADDR;
  DPRINTF("XOSD: reading ELF into memory buffer of size %x @ 0x%x\n", size, (unsigned int)dst);
  int res = read(fd, dst, size);
  close(fd);
  if (res != size) {
    DPRINTF("XOSD: unexpected size: read %d bytes out of %d\n", res, size);
    return -ENOENT;
  }

  if (!(res = SecrInit())) {
    DPRINTF("XOSD: failed to init libsecr: %d\n", res);
    return res;
  }
  char *newdst = NULL;
  if (!(newdst = SecrDiskBootFile(dst))) {
    DPRINTF("XOSD: failed to decrypt\n");
    return -EINVAL;
  }
  size = (size - (newdst - dst));
  DPRINTF("XOSD: decrypted successfully @ 0x%x with size %x\n", (unsigned int)newdst, size);
  SecrDeinit();

  umountPFS();

  argv[0] = "rom0:HDDBOOT";
  LoadOptions opts = {
      .elfMem = newdst,
      .elfSize = size,
      .argc = argc,
      .argv = argv,
  };
  loadELF(&opts);
  return -ENOENT;
}

// Starts OSDMenu from XFROM.
int startOSDMenu(int argc, char *argv[]) {
  argv[0] = "xfrom:/osdmenu/osdmenu.elf";
  LoadOptions opts = {
      .argc = argc,
      .argv = argv,
  };
  loadELF(&opts);
  return -ENOENT;
}

#ifdef MBR_VHDD
// PSBBN on a disk image: osdboot.elf of __system boots the kernel from the ATA HDD, so start instead the
// self-contained loader (kernel inside) stored next to the image: BB_MMCE.ELF for an image on MMCE, BB_MX4SIO.ELF
// for one on MX4SIO ("mass0:"), BB_USB.ELF for one on USB, in the folder of the image or in the root of the device.
// Assumes the system partition is mounted; returns only if there is no loader.
static void startVhddLoader(void) {
  static char path[192];
  const char *uri = vhddActiveUri;
  const char *colon = strchr(uri, ':');
  const char *slash = strrchr(uri, '/');
  const char *name = !strncmp(uri, "mmce", 4) ? "BB_MMCE.ELF" : !strncmp(uri, "mx4sio", 6) ? "BB_MX4SIO.ELF" : "BB_USB.ELF";
  char dev[16];

  if (!colon || (colon - uri) >= (int)sizeof(dev) - 1)
    return;
  if (!strncmp(uri, "usb", 3)) // usb:, usbN: -> massN:
    sprintf(dev, "mass%c:", (uri[3] >= '0' && uri[3] <= '9') ? uri[3] : '0');
  else if (!strncmp(uri, "mx4sio", 6)) // the only BDM device then
    strcpy(dev, "mass0:");
  else {
    memcpy(dev, uri, colon - uri + 1);
    dev[colon - uri + 1] = '\0';
  }

  for (int i = 0; i < 2; i++) {
    if (i == 0 && slash && slash > colon)
      snprintf(path, sizeof(path), "%s%.*s/%s", dev, (int)(slash - colon - 1), colon + 1, name);
    else
      snprintf(path, sizeof(path), "%s/%s", dev, name);
    if (checkFile(path) < 0)
      continue;

    umountPFS();
    char *largv[] = {path};
    LoadOptions opts = {
        .argc = 1,
        .argv = largv,
    };
#ifdef MBR_DEBUG_SCREEN
    msg("execOSD: PSBBN from disk image %s\n", path);
    sleep(2);
#endif
    executeELF(&opts);
    return;
  }
}
#endif

// Attempts to launch PSBBN, XOSD, HOSDMenu or HOSDSYS. Falls back to OSDSYS
void execOSD(int argc, char *argv[]) {
  if (mountPFS(SYSTEM_PARTITION)) {
#ifdef MBR_DEBUG_SCREEN
    msg("execOSD: mount %s failed -> ROM OSDSYS\n", SYSTEM_PARTITION);
    sleep(2);
#endif
    ExecOSD(argc, argv);
    return;
  }

  // Ensure we always work with initialized argv array
  char **nargv = malloc((argc + 2) * sizeof(char *)); // + 2 to store nargv[0] and possible HOSDMenu -mbrboot argument
  int nargc = argc + 1;
  nargv[0] = NULL;
  if (argv && argc > 0)
    for (int i = 0; i < argc; i++)
      nargv[i + 1] = argv[i];

  if ((settings.flags & FLAG_PREFER_BBN) && (checkFile("pfs0:" OSDBOOT_PFS_PATH) >= 0)) {
#ifdef MBR_VHDD
    if (vhddActiveUri[0] != '\0')
      startVhddLoader();
#endif
    umountPFS();

    if (settings.flags & (FLAG_ENABLE_GAMEID | FLAG_APP_GAMEID))
      gsDisplayGameID("SCPN_601.60");

    // Start PSBBN
    nargv[0] = SYSTEM_PARTITION ":pfs:" OSDBOOT_PFS_PATH;
    if (nargc > 1) // Encrypt arguments
      nargv = encryptOSDBOOTArgs(&nargc, nargv);

    LoadOptions opts = {
        .argc = nargc,
        .argv = nargv,
    };
#ifdef MBR_DEBUG_SCREEN
    msg("execOSD: PSBBN %s\n", nargv[0]);
    sleep(2);
#endif
    executeELF(&opts);
    return;
  }

  if (settings.isPSX)
    startXOSD(nargc, nargv); // Will fail on non-PSX

  startHOSDSYS(nargc, nargv);

  // Else, exec OSDSYS
  // Shutdown dev9
  shutdownDEV9();
#ifdef MBR_DEBUG_SCREEN
  msg("execOSD: fallback ROM OSDSYS\n");
  sleep(2);
#endif
  for (int i = 0; i < argc; i++)
    if (!strcmp("SkipHdd", argv[i]))
      ExecOSD(argc, argv);

  // Add SkipHdd to prevent boot loops
  nargv[0] = "SkipHdd";
  ExecOSD(nargc, nargv);
  return;
}

// Shuts down HDD, dev9 and exits to OSD with arguments
void bootFailWithArgs(char *msg, int argc, char *argv[]) {
  fatalMsg(msg);

  // Execute OSDSYS with the "BootError" argument
  execOSD(argc, argv);
  __builtin_trap();
}

// Shuts down HDD, dev9 and exits to OSD
void bootFail(char *msg) {
  // Execute OSD with the "BootError" argument
  char *args[] = {"BootError"};
  bootFailWithArgs(msg, 1, args);
}
