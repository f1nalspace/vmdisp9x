/*****************************************************************************

Copyright (c) 2024 Jaroslav Hensl <emulator@emulace.cz>

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

*****************************************************************************/

#include "winhack.h"
#include "vmm.h"
#include "vxd.h"

#include "vxd_lib.h"
#include "3d_accel.h"

#include "cursor.h"

#ifdef SVGA
#include "vxd_svga.h"
#endif

#include "wram.h"
#include "code32.h"
#include "vxd_fvm3dx.h"

extern FBHDA_t *hda;

static void *mouse_buffer_mem = NULL;

#define CUR_MIN_SIZE (32*32*4)

#include "vxd_strings.h"

#include "vxd_mouse_conv.h"

/*
 * fvm3dx: the pointer in the display page as well, in the two passes the device draws it with: blendPixels with premultiplied alpha, then
 * xorPixels XORed into the result. The masks in WRAM are expanded to 32 bit pixels already -- a colour one through the palette on an 8 bit
 * screen --, so an AND bit of 1 is a transparent or inverting pixel, 0 an opaque one. The device shows it over 3D windows only; elsewhere the
 * pointer this driver draws into the frame buffer is seen. The interrupt flag is off while the page is written, so a pointer move from the mouse
 * interrupt cannot run into the middle of a shape.
 */
#define FVM3DX_OPAQUE_ALPHA 0xFF000000UL
#define FVM3DX_RGB_MASK 0x00FFFFFFUL
#define FVM3DX_TRANSPARENT_PIXEL 0x00000000UL

static volatile Fvm3dxDisplayPage *fvm3dx_page = NULL;
static DWORD fvm3dx_shape_serial = 0;

/* A locked instruction: every store before it is out of the write-combining buffers before any store after it. */
static void fvm3dx_store_fence()
{
	_asm lock or dword ptr [esp], 0
}

static DWORD fvm3dx_disable_interrupts()
{
	DWORD flags = 0;
	_asm
	{
		pushfd
		pop eax
		mov [flags], eax
		cli
	}
	return flags;
}

static void fvm3dx_restore_interrupts(DWORD flags)
{
	_asm
	{
		mov eax, [flags]
		push eax
		popfd
	}
}

void fvm3dx_page_init(void *page_memory)
{
	volatile Fvm3dxDisplayPage *page = (volatile Fvm3dxDisplayPage*)page_memory;
	memset(page_memory, 0, FVM3DX_DISPLAY_PAGE_SIZE);
	page->version = FVM3DX_DISPLAY_PAGE_VERSION;
	page->sizeInBytes = FVM3DX_DISPLAY_PAGE_SIZE;
	fvm3dx_store_fence();
	page->magic = FVM3DX_DISPLAY_PAGE_MAGIC;
	fvm3dx_store_fence();
	fvm3dx_page = page;
}

/* The shape from the masks in WRAM into the page's two planes, rows of FVM3DX_CURSOR_SIDE_MAXIMUM pixels; the rest stays transparent. */
static void fvm3dx_copy_shape(volatile Fvm3dxDisplayCursor *cursor, LONG width, LONG height)
{
	LONG y;
	LONG x;
	for(y = 0; y < (LONG)FVM3DX_CURSOR_SIDE_MAXIMUM; y++)
	{
		for(x = 0; x < (LONG)FVM3DX_CURSOR_SIDE_MAXIMUM; x++)
		{
			DWORD page_index = (DWORD)y * FVM3DX_CURSOR_SIDE_MAXIMUM + (DWORD)x;
			DWORD blend_pixel = FVM3DX_TRANSPARENT_PIXEL;
			DWORD xor_pixel = FVM3DX_TRANSPARENT_PIXEL;
			if(y < height && x < width)
			{
				DWORD mask_index = (DWORD)y * CURSOR_DMAX + (DWORD)x;
				DWORD and_bits = wram->cursor.andmask[mask_index];
				DWORD xor_bits = wram->cursor.xormask[mask_index] & FVM3DX_RGB_MASK;
				if(and_bits != 0)
				{
					xor_pixel = xor_bits;
				}
				else
				{
					blend_pixel = FVM3DX_OPAQUE_ALPHA | xor_bits;
				}
			}
			cursor->blendPixels[page_index] = blend_pixel;
			cursor->xorPixels[page_index] = xor_pixel;
		}
	}
}

/* Position and visibility for the device; with_shape after a new shape, then the pixels as well. */
static void fvm3dx_publish_cursor(BOOL with_shape)
{
	volatile Fvm3dxDisplayCursor *cursor;
	DWORD interrupt_flags;
	DWORD odd_sequence;
	LONG width;
	LONG height;
	BOOL visible;
	if(fvm3dx_page == NULL)
	{
		return;
	}
	cursor = &fvm3dx_page->cursor;
	interrupt_flags = fvm3dx_disable_interrupts();
	odd_sequence = cursor->sequence | 1;
	cursor->sequence = odd_sequence;
	fvm3dx_store_fence();
	if(with_shape)
	{
		width = wram->regs.s.cursor_w;
		height = wram->regs.s.cursor_h;
		if(width > CURSOR_DMAX)
		{
			width = CURSOR_DMAX;
		}
		if(height > CURSOR_DMAX)
		{
			height = CURSOR_DMAX;
		}
		fvm3dx_copy_shape(cursor, width, height);
		cursor->width = (DWORD)width;
		cursor->height = (DWORD)height;
		cursor->hotSpotX = wram->regs.s.cursor_spotx;
		cursor->hotSpotY = wram->regs.s.cursor_spoty;
		fvm3dx_shape_serial++;
		cursor->shapeSerial = fvm3dx_shape_serial;
	}
	cursor->x = wram->regs.s.cursor_x + wram->regs.s.cursor_spotx;
	cursor->y = wram->regs.s.cursor_y + wram->regs.s.cursor_spoty;
	visible = wram->regs.s.cursor_visible && !wram->regs.s.cursor_empty;
	cursor->visible = visible ? 1 : 0;
	fvm3dx_store_fence();
	cursor->sequence = odd_sequence + 1;
	fvm3dx_store_fence();
	fvm3dx_restore_interrupts(interrupt_flags);
}

void *mouse_buffer()
{
	if(mouse_buffer_mem == NULL)
	{
		mouse_buffer_mem = (void*)_PageAllocate(RoundToPages(MOUSE_BUFFER_SIZE), PG_SYS, 0, 0, PAGE_ALLOC_MIN, PAGE_ALLOC_MAX, NULL, PAGEFIXED|PAGEUSEALIGN);
	}
	
	return mouse_buffer_mem;
}

static void mouse_notify_accel()
{
	hda->flags |= FB_MOUSE_NO_BLIT;
}

BOOL mouse_load()
{
	DWORD ms = 0;
	void *andmask_ptr;
	void *xormask_ptr;
	CURSORSHAPE *cur;
	DWORD cbw;
	LONG x, y;
	
	//dbg_printf(dbg_mouse_load);
	
	if(!mouse_buffer_mem) return FALSE;
		
#ifdef SVGA
	if(SVGA_mouse_hw())
	{
		BOOL r = SVGA_mouse_load();
		wram->regs.s.cursor_empty = 1;
		wram->regs.s.cursor_visible = 0;
		mouse_notify_accel();
		return r;
	}
#endif

	cur = (CURSORSHAPE*)mouse_buffer_mem;
	
	/* erase cursor if present */
	FBHDA_access_begin(FBHDA_ACCESS_MOUSE_MOVE);

	/* check and alocate/resize buffer */
	ms = (cur->cx * cur->cy * 4);
	if(ms < CUR_MIN_SIZE)
		ms = CUR_MIN_SIZE;


	x = wram->regs.s.cursor_x + wram->regs.s.cursor_spotx;
	y = wram->regs.s.cursor_y + wram->regs.s.cursor_spoty;

	wram->regs.s.cursor_spotx = cur->xHotSpot;
	wram->regs.s.cursor_spoty = cur->yHotSpot;

	wram->regs.s.cursor_x = x - wram->regs.s.cursor_spotx;
	wram->regs.s.cursor_y = y - wram->regs.s.cursor_spoty;
	wram->regs.s.cursor_w = cur->cx;
	wram->regs.s.cursor_h = cur->cy;

	andmask_ptr = (void*)(cur + 1);
	xormask_ptr = (void*)(((BYTE*)andmask_ptr) + cur->cbWidth*cur->cy);

	/* AND mask (always 1bpp) */
	expandmask(cur, cur->cbWidth, andmask_ptr, wram->cursor.andmask, 1);
	
	/* XOR mask (1bpp or screen bpp) */
	if(cur->BitsPixel == 1)
	{
		expandmask(cur, cur->cbWidth, xormask_ptr, wram->cursor.xormask, 1);
	}
	else
	{
		cbw = (cur->BitsPixel * cur->cx + 7) / 8;
		expandmask(cur, cbw, xormask_ptr, wram->cursor.xormask, cur->BitsPixel);
	}
	
	wram->regs.s.cursor_empty = cursor_is_empty();
	wram->regs.s.cursor_visible  = !wram->regs.s.cursor_empty;
	
	//dbg_printf(dbg_mouse_status, mouse_valid, mouse_visible, mouse_empty);
	
	//dbg_printf(dbg_cursor_empty, mouse_empty);

	/* blit new cursor */
	FBHDA_access_end(FBHDA_ACCESS_MOUSE_MOVE);
	
	mouse_notify_accel();
	
	fvm3dx_publish_cursor(TRUE);
	
	return TRUE;
}

void mouse_move(int x, int y)
{
	//dbg_printf(dbg_mouse_move, x, y);
	
#ifdef SVGA
	if(SVGA_mouse_hw())
	{
		SVGA_mouse_move(x, y);
		return;
	}
#endif
	
	if(wram->regs.s.cursor_visible)
	{
		FBHDA_access_begin(FBHDA_ACCESS_MOUSE_MOVE);
		wram->regs.s.cursor_x = x - wram->regs.s.cursor_spotx;
		wram->regs.s.cursor_y = y - wram->regs.s.cursor_spoty;
		FBHDA_access_end(FBHDA_ACCESS_MOUSE_MOVE);
	}
	else
	{
		wram->regs.s.cursor_x = x - wram->regs.s.cursor_spotx;
		wram->regs.s.cursor_y = y - wram->regs.s.cursor_spoty;
	}
	
	fvm3dx_publish_cursor(FALSE);
}

void mouse_show()
{
	//dbg_printf(dbg_mouse_show);
	
#ifdef SVGA
	if(SVGA_mouse_hw())
	{
		SVGA_mouse_show();
		return;
	}
#endif
	FBHDA_access_begin(FBHDA_ACCESS_MOUSE_MOVE);
	wram->regs.s.cursor_visible = !wram->regs.s.cursor_empty;
	FBHDA_access_end(FBHDA_ACCESS_MOUSE_MOVE);
	
	mouse_notify_accel();
	
	fvm3dx_publish_cursor(FALSE);
}

void mouse_hide()
{
	//dbg_printf(dbg_mouse_hide);
	
#ifdef SVGA
	if(SVGA_mouse_hw())
	{
		SVGA_mouse_hide(FALSE);
		return;
	}
#endif
	
	FBHDA_access_begin(FBHDA_ACCESS_MOUSE_MOVE);
	wram->regs.s.cursor_visible = 0;
	FBHDA_access_end(FBHDA_ACCESS_MOUSE_MOVE);
	
	mouse_notify_accel();
	
	fvm3dx_publish_cursor(FALSE);
}

void mouse_invalidate()
{
	//dbg_printf(dbg_mouse_invalidate);
	
#ifdef SVGA
	if(SVGA_mouse_hw())
	{
		SVGA_mouse_hide(TRUE);
		return;
	}
#endif
	
	wram->regs.s.cursor_empty   = 0;
	wram->regs.s.cursor_visible = 0;
	mouse_notify_accel();
	
	fvm3dx_publish_cursor(FALSE);
}

BOOL mouse_get_rect(DWORD *ptr_left, DWORD *ptr_top,
	DWORD *ptr_right, DWORD *ptr_bottom)
{
	LONG mx;
	LONG my;
	LONG mw;
	LONG mh;
	
	if(wram->regs.s.cursor_visible)
	{
		mw = wram->regs.s.cursor_w;
		mx = wram->regs.s.cursor_x;
		
		if(mx < 0)
		{
			mw += mx;
			mx = 0;
		}
		
		if(mx + mw > wram->regs.s.width)
		{
			mw = wram->regs.s.width - mx;
		}
		
		mh = wram->regs.s.cursor_h;
		my = wram->regs.s.cursor_y;
		
		if(my < 0)
		{
			mh += my;
			my = 0;
		}
		
		if(my + mh > wram->regs.s.height)
		{
			mh = wram->regs.s.height - my;
		}
		
		if(mw > 0 && mh > 0)
		{
			*ptr_left    = (DWORD)mx;
			*ptr_top     = (DWORD)my;
			*ptr_right   = (DWORD)(mx + mw);
			*ptr_bottom  = (DWORD)(my + mh);
			
			return TRUE;
		}
	}

	return FALSE;
}
