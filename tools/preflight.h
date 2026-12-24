#ifndef USB_DISPLAY_PREFLIGHT_H
#define USB_DISPLAY_PREFLIGHT_H

/* Read-only display safety check. Never loads or unloads kernel modules. */
int preflight_check(void);

#endif
