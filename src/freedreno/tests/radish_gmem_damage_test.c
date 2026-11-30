#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

struct rd_gmem_draw_seg { int64_t minx, miny, maxx, maxy; };
struct fd_dev_info { uint32_t tile_align_w, tile_align_h, tile_max_w, tile_max_h; };
static int64_t debug_get_option_gmem_fp16_bin_w(void) { return 0; }
static int64_t debug_get_option_gmem_fp16_bin_h(void) { return 0; }
#define align(v, a) (((v) + (a) - 1) & ~((a) - 1))
#include "gmem_damage_under_test.h"

int main(void)
{
   const struct fd_dev_info info = {64, 32, 1024, 1024};
   struct rd_gmem_layout tile;
   assert(!rd_gmem_layout_init(&tile, 4, 0, 1024, &info, 256 * 1024));
   assert(rd_gmem_layout_init(&tile, 4, 1003, 1997, &info, 256 * 1024));
   assert(tile.bin_w && tile.bin_h && tile.bin_w <= info.tile_max_w && tile.bin_h <= info.tile_max_h);
   assert(!(tile.bin_w % 64) && !(tile.bin_h % 32));
   assert((uint64_t)tile.bin_w * tile.bin_h * 4 <= 256 * 1024);
   assert(!rd_gmem_layout_init(&tile, 4, UINT32_MAX, UINT32_MAX, &info, 256 * 1024));
   struct rd_gmem_draw_seg draws[] = {{64,96,768,896},{0,0,0,0},{900,1024,1003,1997}};
   assert(!rd_gmem_tile_has_draws(draws,0,64,256,64,256));
   assert(rd_gmem_tile_has_draws(draws,3,64,256,64,256));
   assert(!rd_gmem_tile_has_draws(draws,3,0,256,64,256));
   assert(!rd_gmem_tile_has_draws(draws,3,768,256,128,256));
   assert(rd_gmem_tile_has_draws(draws,3,896,1024,128,256));
   assert(!rd_gmem_tile_has_draws(draws,3,896,768,128,256));
   draws[0] = (struct rd_gmem_draw_seg){-100,-100,-1,-1};
   assert(!rd_gmem_tile_has_draws(draws,1,0,0,64,256));
   draws[0] = (struct rd_gmem_draw_seg){63,255,65,257};
   assert(rd_gmem_tile_has_draws(draws,1,0,0,64,256));
   assert(rd_gmem_tile_has_draws(draws,1,64,256,64,256));
   draws[0] = (struct rd_gmem_draw_seg){0,0,8192,8192};
   assert(rd_gmem_tile_has_draws(draws,1,8128,7936,64,256));
   draws[0] = (struct rd_gmem_draw_seg){100,100,20,20};
   assert(!rd_gmem_tile_has_draws(draws,1,0,0,128,128));
   puts("GMEM_DAMAGE PASS: half-open bounds, partial tiles, empty and negative regions, multiple draws");
   return 0;
}
