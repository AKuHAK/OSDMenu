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
} VhddHint;

// Loads IOP modules
int initModules(TargetDevice device);
int initModulesWithVhdd(TargetDevice device, const char *vhddUri, VhddHint hint);

// Flushes the HDD, powers off DEV9 and turns the console off
void powerOffPS2();

#endif
