#ifndef _INIT_H_
#define _INIT_H_

typedef enum {
  Target_Default,
  Target_HDD,
  Target_XFROM,
} TargetDevice;

typedef enum {
  VhddHint_Auto = 0,
  VhddHint_MMCE,
  VhddHint_USB,
  VhddHint_UDPFS,
  VhddHint_MX4SIO,
} VhddHint;

// Loads IOP modules
int initModules(TargetDevice device);
int initModulesWithVhdd(TargetDevice device, const char *vhddUri, VhddHint hint);

#ifdef MBR_VHDD
// URI of the disk image atad_vhdd mounted as hdd0: (such as "mmce0:/PSBBN/psbbn.img" or "mx4sio:/PSBBN/psbbn.img");
// empty when hdd0: is the ATA HDD
extern char vhddActiveUri[128];
#endif

// Flushes the HDD, powers off DEV9 and turns the console off
void powerOffPS2();

#endif
