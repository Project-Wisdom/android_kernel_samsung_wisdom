/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_INPUT_ZINITIX_PEN_NOTIFY_H
#define _LINUX_INPUT_ZINITIX_PEN_NOTIFY_H

#include <linux/types.h>

#if IS_ENABLED(CONFIG_TOUCHSCREEN_ZINITIX_ZT75XX_WISDOM)
void zinitix_notify_pen_hover(bool active);
#else
static inline void zinitix_notify_pen_hover(bool active)
{
}
#endif

#endif /* _LINUX_INPUT_ZINITIX_PEN_NOTIFY_H */
