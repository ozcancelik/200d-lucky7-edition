/* Lossless raw compression */

#ifndef _lossless_h_
#define _lossless_h_

/* to be called before anything else; 1 = success */
int lossless_init();

/* returns output size if successful, negative on error */
int lossless_compress_raw(struct raw_info * raw_info, struct memSuite * output_memsuite);

/* compress a rectangle cropped from a source buffer */
/* similar to edmac_copy_rectangle */
int lossless_compress_raw_rectangle(
    struct memSuite * dst_suite, void * src,
    int src_width, int src_x, int src_y,
    int width, int height
);

/* DIGIC 7: input bit depth and frame slot bit depth (14, 12 or 10), call before compressing */
void lossless_set_bpp(int src_bpp, int out_bpp);

/* DIGIC 7: 1 = Huffman tables measured from the image, 0 = fixed ones */
void lossless_set_dynamic(int enabled);

int lossless_decompress_raw(
    struct memSuite * src, void * dst,
    int width, int height,
    int output_bpp
);


#endif
