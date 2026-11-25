#ifndef _INIT_H_
#define _INIT_H_

typedef enum {
  Target_Default,
  Target_HDD,
  Target_XFROM,
} TargetDevice;

// Loads IOP modules
int initModules(TargetDevice device);

// Flushes the HDD, powers off DEV9 and turns the console off
void powerOffPS2();

#endif
