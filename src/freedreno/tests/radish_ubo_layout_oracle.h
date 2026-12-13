/* SPDX-License-Identifier: MIT */
/* Independent CPU packing oracle shared only by the GPU probe. */
static unsigned
ubo_offsets(bool compact, unsigned offsets[30])
{
   unsigned n=0;
   for(unsigned i=0;i<4;i++) offsets[n++]=i*(compact?4:16);
   for(unsigned i=0;i<3;i++) for(unsigned j=0;j<2;j++) offsets[n++]=(compact?16:64)+i*(compact?8:16)+j*4;
   for(unsigned a=0;a<2;a++) {
      unsigned base=(compact?40:112)+a*(compact?24:64);
      for(unsigned i=0;i<2;i++) offsets[n++]=base+i*(compact?4:16);
      for(unsigned i=0;i<2;i++) for(unsigned j=0;j<2;j++) offsets[n++]=base+(compact?8:32)+i*(compact?8:16)+j*4;
   }
   for(unsigned c=0;c<2;c++) for(unsigned r=0;r<2;r++) offsets[n++]=(compact?88:240)+c*(compact?8:16)+r*4;
   for(unsigned c=0;c<2;c++) for(unsigned r=0;r<2;r++) offsets[n++]=(compact?104:272)+r*(compact?8:16)+c*4;
   return n;
}
