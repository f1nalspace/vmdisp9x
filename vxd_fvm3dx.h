/*
 * fvm3dx: the display page of the fvm3dx device, the last FVM3DX_DISPLAY_PAGE_SIZE bytes of the video memory (fvm3dx_display_page.h in the
 * fvm3dx project's shared/). The qemu driver keeps them free and sets the page up; the pointer code writes the pointer into it, which the
 * device draws over 3D windows. The visible part of those windows is written by fvm3dx.vxd.
 */
#ifndef __VXD_FVM3DX_H__INCLUDED__
#define __VXD_FVM3DX_H__INCLUDED__

#include "fvm3dx_display_page.h"

/* Clears the page and writes its magic last; from then on the pointer goes into it as well. */
void fvm3dx_page_init(void *page_memory);

#endif /* __VXD_FVM3DX_H__INCLUDED__ */
