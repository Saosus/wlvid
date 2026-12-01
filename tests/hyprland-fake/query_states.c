#include "wlvid.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char**argv){
  PauseMode m = !strcmp(argv[1],"covered")?PAUSE_COVERED: !strcmp(argv[1],"any")?PAUSE_ANY: !strcmp(argv[1],"tiled")?PAUSE_TILED:PAUSE_FULLSCREEN;
  HyprlandIPC*h=hyprland_create(m,0.9,false); if(!h){puts("no ipc");return 1;}
  HyprMonitorState st[MAX_MONITORS]; int n=hyprland_query_states(h,st,MAX_MONITORS);
  printf("%-10s", argv[1]); for(int i=0;i<n;i++) printf(" %s=%s",st[i].name,st[i].paused?"PAUSE":"play"); printf("\n"); return 0;}
