#include "common.h"
#include "config.h"
#include "crypto.h"
#include "disc.h"
#include "dprintf.h"
#include "handlers.h"
#include "hdd.h"
#include "init.h"
#include <fcntl.h>
#include <kernel.h>
#include <libpad.h>
#include <ps2sdkapi.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Placeholder entrypoint function for the PS2SDK crt0, to be placed at
// 0x100000. Jumps to the actual entrypoint (__start)
__attribute__((weak)) void __start();
__attribute__((noreturn)) void __entrypoint() {
  asm volatile("# Jump to crt0 __start \n"
               "j      %0              \n"
               :
               : "Csy"(__start)
               :);
  __builtin_unreachable();
}

// Reduce binary size by disabling unneeded functionality
void _libcglue_timezone_update() {}
void _libcglue_rtc_update() {}
PS2_DISABLE_AUTOSTART_PTHREAD();

// Initiailizes the pad library and returns the button pressed
TriggerType readPad();

int main(int argc, char *argv[]) {
#ifdef MBR_DEBUG_SCREEN
  msg("OSDMBR debug: argc=%d\n", argc);
  for (int i = 0; i < argc; i++)
    msg("  argv[%d]=%s\n", i, argv[i] ? argv[i] : "(null)");
#endif

  int mbrArgsDecrypted = 0;
  if (argc > 1 && argv[0] && !strcmp(argv[0], "rom0:MBRBOOT")) {
    DPRINTF("Decrypting PSBBN MBR arguments\n");
    argv = decryptMBRBOOTArgs(&argc, argv);
    mbrArgsDecrypted = 1;
  }

  const char *vhddUri = NULL;
  VhddHint vhddHint = VhddHint_Auto;
  for (int i = 1; i < argc; i++) {
    if (!argv[i])
      continue;
    if (!strncmp(argv[i], "-vhdd=", 6)) {
      vhddUri = &argv[i][6];
      for (int j = i; j < argc - 1; j++)
        argv[j] = argv[j + 1];
      argc--;
      i--;
      continue;
    }
    if (vhddHint == VhddHint_Auto) {
      if (!strcmp(argv[i], "-bsd=mx4sio"))
        vhddHint = VhddHint_MX4SIO;
      else if (!strcmp(argv[i], "-bsd=mmce") || !strncmp(argv[i], "mmce", 4) || strstr(argv[i], "=mmce"))
        vhddHint = VhddHint_MMCE;
      else if (!strcmp(argv[i], "-bsd=usb") || !strncmp(argv[i], "mass", 4) || !strncmp(argv[i], "usb:", 4) || strstr(argv[i], "=usb"))
        vhddHint = VhddHint_USB;
      else if (!strcmp(argv[i], "-bsd=udpfs") || !strncmp(argv[i], "udp", 3) || strstr(argv[i], "=udp"))
        vhddHint = VhddHint_UDPFS;
    }
  }

  // Initialize IOP modules
  int res = 0;
  if ((res = initModulesWithVhdd(Target_Default, vhddUri, vhddHint))) {
    fatalMsg("Failed to initialize IOP modules");
    char *args[] = {"BootError"};
    ExecOSD(1, args);
    return res;
  }
#ifdef MBR_DEBUG_SCREEN
  msg("initModules OK\n");
#endif

  if (argc > 1) {
    if (!mbrArgsDecrypted && !strcmp(argv[0], "rom0:MBRBOOT")) {
      DPRINTF("Decrypting PSBBN MBR arguments\n");
      argv = decryptMBRBOOTArgs(&argc, argv);
    }

    // Check if filesystems need checking
    if (strcmp(argv[1], "SkipFsck")) {
      res = isFsckRequired();
      if (res != 0) {
        if (res < 0)
          fatalMsg("Failed to launch the fsck utility to check the hard drive "
                   "for errors");
        else {
          // Run fsck
          runFsck();
          // Fail to OSD
          fatalMsg("Failed to launch the fsck utility to check the hard drive "
                   "for errors");
        }

        // Fail to OSDSYS
        shutdownDEV9();
        char *args[] = {"BootError"};
        ExecOSD(1, args);
      }
    }
  }

  if ((res = loadConfig()))
    DPRINTF("WARN: Failed to load the config file: %d, will use defaults\n", res);
#ifdef MBR_DEBUG_SCREEN
  msg("loadConfig -> %d (flags=0x%x, psx=%d)\n", res, settings.flags, settings.isPSX);
#endif

  initializeOSDConfig();

  // Handle OSD arguments when there are any additional arguments when running
  // as rom0:MBRBOOT or rom0:HDDBOOT
  if ((argc > 1) && (!strcmp(argv[0], "rom0:MBRBOOT") || !strcmp(argv[0], "rom0:HDDBOOT")) && (strlen(argv[1]) > 0))
    return handleOSDArgs(argc, argv);

  // Else, read controller inputs
  TriggerType trigger = readPad();
#ifdef MBR_DEBUG_SCREEN
  msg("Pad trigger=%d\n", trigger);
#endif

  // Handle paths
  launchPath *lpath = settings.paths;
  linkedStr *lstr;
  int argIdx = 0;
  while (lpath != NULL) {
    if (lpath->trigger != trigger) {
      lpath = lpath->next;
      continue;
    }
    lstr = lpath->paths;

    DPRINTF("Found an entry for trigger %d: argc is %d\n", lpath->trigger, lpath->argCount);

    // Assemble argv
    char **args = malloc(sizeof(char **) * (lpath->argCount + 2)); // Reserve two more for argv[0] and
                                                                   // possible HOSDMenu -mbrboot flag
    args[0] = strdup(lstr->str);
    argIdx = 1; // Reused as argc
    if (lpath->argCount > 0) {
      linkedStr *arg = lpath->args;
      while (arg != NULL) {
        args[argIdx++] = strdup(arg->str);
        arg = arg->next;
      }
    }

    // Try all defined paths
    while (lstr != NULL) {
      DPRINTF("Trying path %s\n", args[0]);
#ifdef MBR_DEBUG_SCREEN
      msg("Try path: %s\n", args[0]);
#endif
      res = handleConfigPath(argIdx, args);
      DPRINTF("Failed to start: %d\n", res);
#ifdef MBR_DEBUG_SCREEN
      msg("Path failed: %d\n", res);
#endif
      lstr = lstr->next;
    }

    for (int i = 0; i < argIdx; i++)
      free(args[i]);
    free(args);

    lpath = lpath->next;
  }

  // Fallback to loading HOSDMenu/HOSDSYS/PSBBN, skipping the HDD Update check
  // to prevent boot loops
  DPRINTF("All paths were tried, falling back to OSD\n");
  char *args[] = {"SkipHdd"};
  execOSD(1, args);
}

// Initiailizes the pad library and returns the button pressed
TriggerType readPad() {
  static char pad1Buf[256] __attribute__((aligned(64)));
  static char pad2Buf[256] __attribute__((aligned(64)));
  TriggerType t = TRIGGER_TYPE_AUTO;
  struct padButtonStatus buttons;
  uint32_t paddata = 0;

  int res = padInit(0);
  if (res != 1)
    return t;

  int retries = 10;
  while (retries--) {
    res = padPortOpen(0, 0, pad1Buf) | padPortOpen(1, 0, pad2Buf);
    if (res != 0)
      goto ready;
  }
  padEnd();
  return t;

ready:
  for (int i = 0; i < 2; i++) {
    retries = 5;
    while ((res = padGetState(i, 0))) {
      switch (res) {
      case PAD_STATE_DISCONN:
      case PAD_STATE_STABLE:
      case PAD_STATE_FINDCTP1:
        goto next;
      case PAD_STATE_ERROR:
        // Some PSX consoles have issues initializing the pad instantly
        // Spamming padGetState without any delay results in padRead always returning 0
        if (retries == 0)
          goto next;
        retries--;
        sleep(1);
      default:
        continue;
      }
    }
  next:
  }

  retries = 10;
  while (retries--) {
    for (int i = 0; i < 2; i++) {
      if ((res = padRead(i, 0, &buttons)) != 0) {
        paddata = (0xffff ^ buttons.btns) & ~paddata;
        if (paddata & PAD_START) {
          t = TRIGGER_TYPE_START;
          goto exit;
        }
        if (paddata & PAD_SELECT) {
          t = TRIGGER_TYPE_SELECT;
          goto exit;
        }
        if (paddata & PAD_TRIANGLE) {
          t = TRIGGER_TYPE_TRIANGLE;
          goto exit;
        }
        if (paddata & PAD_CIRCLE) {
          t = TRIGGER_TYPE_CIRCLE;
          goto exit;
        }
        if (paddata & PAD_CROSS) {
          t = TRIGGER_TYPE_CROSS;
          goto exit;
        }
        if (paddata & PAD_SQUARE) {
          t = TRIGGER_TYPE_SQUARE;
          goto exit;
        }
        if (paddata & PAD_UP) {
          t = TRIGGER_TYPE_UP;
          goto exit;
        }
        if (paddata & PAD_DOWN) {
          t = TRIGGER_TYPE_DOWN;
          goto exit;
        }
        if (paddata & PAD_LEFT) {
          t = TRIGGER_TYPE_LEFT;
          goto exit;
        }
        if (paddata & PAD_RIGHT) {
          t = TRIGGER_TYPE_RIGHT;
          goto exit;
        }
        if (paddata & PAD_L1) {
          t = TRIGGER_TYPE_L1;
          goto exit;
        }
        if (paddata & PAD_L2) {
          t = TRIGGER_TYPE_L2;
          goto exit;
        }
        if (paddata & PAD_R1) {
          t = TRIGGER_TYPE_R1;
          goto exit;
        }
        if (paddata & PAD_R2) {
          t = TRIGGER_TYPE_R2;
          goto exit;
        }
      }
    }
  }

exit:
  padPortClose(0, 0);
  padPortClose(1, 0);
  padEnd();
  return t;
}
