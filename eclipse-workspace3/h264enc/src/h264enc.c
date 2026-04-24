#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <stdint.h>

/*
  h.264 encoder using i_pcm (raw) blocks.
  constraint: lowercase, no underscores, 3.5 naming.
*/

#define intwidth 640
#define intheigh 480
#define intfps   30

/* bitstream writer structure */
typedef struct {
    uint8_t *ptrbase;
    int      intbyte; // byte offset
    int      intbit;  // bit offset (0-7)
    int      intsize; // max size
} bitstru;

/* v4l2 buffer map */
struct bufmap {
    void   *ptrstart;
    size_t  memlen;
};

/* bitstream helper: write n bits */
void bitwrite(bitstru *ptrbs, uint32_t intval, int intbits) {
    int i;
    for (i = intbits - 1; i >= 0; i--) {
        if (ptrbs->intbyte >= ptrbs->intsize) return;

        int bit = (intval >> i) & 1;
        if (bit) {
            ptrbs->ptrbase[ptrbs->intbyte] |= (1 << (7 - ptrbs->intbit));
        }

        ptrbs->intbit++;
        if (ptrbs->intbit == 8) {
            ptrbs->intbit = 0;
            ptrbs->intbyte++;
            ptrbs->ptrbase[ptrbs->intbyte] = 0;
        }
    }
}

/* bitstream helper: align to byte boundary */
void bitalign(bitstru *ptrbs) {
    if (ptrbs->intbit > 0) {
        bitwrite(ptrbs, 0, 8 - ptrbs->intbit);
    }
}

/* h.264: write nal start code (0x00000001) */
void h264start(FILE *filout) {
    uint8_t arrstart[] = {0, 0, 0, 1};
    fwrite(arrstart, 1, 4, filout);
}

/* h.264: sps (sequence parameter set) */
void h264sps(FILE *filout) {
    uint8_t arrsps[32];
    bitstru bitbs;

    memset(arrsps, 0, sizeof(arrsps));
    bitbs.ptrbase = arrsps;
    bitbs.intbyte = 0;
    bitbs.intbit  = 0;
    bitbs.intsize = 32;

    // header: forbidden(1)+ref(2)+type(5) -> 7 (sps)
    bitwrite(&bitbs, 0x67, 8);

    // profile_idc: 66 (baseline)
    bitwrite(&bitbs, 66, 8);
    // constraints (set0)
    bitwrite(&bitbs, 0, 8);
    // level_idc: 30 (3.0)
    bitwrite(&bitbs, 30, 8);

    // seq_parameter_set_id: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);

    // log2_max_frame_num_minus4: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);

    // pic_order_cnt_type: 2 (ue -> 011 -> 3? no, simple type 2 is value 2 -> 011)
    // encoding 2 as ue(v): 011
    bitwrite(&bitbs, 0, 1);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 1, 1);

    // num_ref_frames: 1 (ue -> 010)
    bitwrite(&bitbs, 0, 1);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 0, 1);

    // gaps_in_frame_num_value_allowed_flag: 0
    bitwrite(&bitbs, 0, 1);

    // pic_width_in_mbs_minus1: 39 (640/16 - 1) -> 100111
    // ue(39): 00000101000
    bitwrite(&bitbs, 0, 5);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 0, 1);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 0, 1);
    bitwrite(&bitbs, 0, 1);
    bitwrite(&bitbs, 0, 1);

    // pic_height_in_map_units_minus1: 29 (480/16 - 1) -> 11101
    // ue(29): 00000111110
    bitwrite(&bitbs, 0, 5);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 1, 1);
    bitwrite(&bitbs, 0, 1);

    // frame_mbs_only_flag: 1
    bitwrite(&bitbs, 1, 1);

    // direct_8x8_inference_flag: 1
    bitwrite(&bitbs, 1, 1);

    // frame_cropping_flag: 0
    bitwrite(&bitbs, 0, 1);

    // vui_parameters_present_flag: 0
    bitwrite(&bitbs, 0, 1);

    // rbsp trailing
    bitwrite(&bitbs, 1, 1);
    bitalign(&bitbs);

    h264start(filout);
    fwrite(arrsps, 1, bitbs.intbyte, filout);
}

/* h.264: pps (picture parameter set) */
void h264pps(FILE *filout) {
    uint8_t arrpps[16];
    bitstru bitbs;

    memset(arrpps, 0, sizeof(arrpps));
    bitbs.ptrbase = arrpps;
    bitbs.intbyte = 0;
    bitbs.intbit  = 0;
    bitbs.intsize = 16;

    // header: type 8 (pps) -> 0x68
    bitwrite(&bitbs, 0x68, 8);

    // pic_parameter_set_id: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);
    // seq_parameter_set_id: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);
    // entropy_coding_mode_flag: 0 (cavlc)
    bitwrite(&bitbs, 0, 1);
    // bottom_field_pic_order_in_frame_present_flag: 0
    bitwrite(&bitbs, 0, 1);
    // num_slice_groups_minus1: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);
    // num_ref_idx_l0_default_active_minus1: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);
    // num_ref_idx_l1_default_active_minus1: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);
    // weighted_pred_flag: 0
    bitwrite(&bitbs, 0, 1);
    // weighted_bipred_idc: 0
    bitwrite(&bitbs, 0, 2);
    // pic_init_qp_minus26: 0 (ue -> 1) -> qp 26
    bitwrite(&bitbs, 1, 1);
    // pic_init_qs_minus26: 0 (ue -> 1)
    bitwrite(&bitbs, 1, 1);
    // chroma_qp_index_offset: 0 (se -> 1)
    bitwrite(&bitbs, 1, 1);
    // deblocking_filter_control_present_flag: 0
    bitwrite(&bitbs, 0, 1);
    // constrained_intra_pred_flag: 0
    bitwrite(&bitbs, 0, 1);
    // redundant_pic_cnt_present_flag: 0
    bitwrite(&bitbs, 0, 1);

    // rbsp trailing
    bitwrite(&bitbs, 1, 1);
    bitalign(&bitbs);

    h264start(filout);
    fwrite(arrpps, 1, bitbs.intbyte, filout);
}

int main(void) {
    int     intfd;
    FILE   *filout;
    struct  v4l2_capability  capdev;
    struct  v4l2_format      fmtset;
    struct  v4l2_requestbuffers reqbuf;
    struct  v4l2_buffer      bufinfo;
    struct  bufmap          *ptrmap;
    enum    v4l2_buf_type    typbuf;
    uint8_t *ptryuv; // hold i420 frame

    // 1. open device
    intfd = open("/dev/video0", O_RDWR);
    if (intfd < 0) return 1;

    // 2. format
    memset(&fmtset, 0, sizeof(fmtset));
    fmtset.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmtset.fmt.pix.width = intwidth;
    fmtset.fmt.pix.height = intheigh;
    fmtset.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmtset.fmt.pix.field = V4L2_FIELD_NONE;
    ioctl(intfd, VIDIOC_S_FMT, &fmtset);

    // 3. req buffers
    memset(&reqbuf, 0, sizeof(reqbuf));
    reqbuf.count = 2;
    reqbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    reqbuf.memory = V4L2_MEMORY_MMAP;
    ioctl(intfd, VIDIOC_REQBUFS, &reqbuf);

    ptrmap = calloc(reqbuf.count, sizeof(*ptrmap));

    for (int i = 0; i < reqbuf.count; ++i) {
        memset(&bufinfo, 0, sizeof(bufinfo));
        bufinfo.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        bufinfo.memory = V4L2_MEMORY_MMAP;
        bufinfo.index = i;
        ioctl(intfd, VIDIOC_QUERYBUF, &bufinfo);
        ptrmap[i].memlen = bufinfo.length;
        ptrmap[i].ptrstart = mmap(NULL, bufinfo.length, PROT_READ | PROT_WRITE, MAP_SHARED, intfd, bufinfo.m.offset);
        ioctl(intfd, VIDIOC_QBUF, &bufinfo);
    }

    // alloc internal i420 buffer
    ptryuv = malloc(intwidth * intheigh * 3 / 2);

    // open output
    filout = fopen("out.h264", "wb");
    h264sps(filout);
    h264pps(filout);

    typbuf = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(intfd, VIDIOC_STREAMON, &typbuf);

    // capture 30 frames
    for (int intcnt = 0; intcnt < 30; intcnt++) {
        memset(&bufinfo, 0, sizeof(bufinfo));
        bufinfo.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        bufinfo.memory = V4L2_MEMORY_MMAP;
        ioctl(intfd, VIDIOC_DQBUF, &bufinfo);

        // convert yuyv to i420
        uint8_t *ptrraw = (uint8_t*)ptrmap[bufinfo.index].ptrstart;
        uint8_t *ptry   = ptryuv;
        uint8_t *ptru   = ptryuv + (intwidth * intheigh);
        uint8_t *ptrv   = ptru + (intwidth * intheigh / 4);

        for (int y = 0; y < intheigh; y++) {
            for (int x = 0; x < intwidth; x += 2) {
                int idx = (y * intwidth * 2) + (x * 2);
                ptry[y * intwidth + x]     = ptrraw[idx];
                ptry[y * intwidth + x + 1] = ptrraw[idx + 2];
                if (y % 2 == 0) {
                    ptru[(y/2) * (intwidth/2) + (x/2)] = ptrraw[idx + 1];
                    ptrv[(y/2) * (intwidth/2) + (x/2)] = ptrraw[idx + 3];
                }
            }
        }

        // encode slice (IDR)
        // simplistic approach: 1 slice per frame, all mb are i_pcm
        uint8_t arrhead[100];
        bitstru bitbs;
        bitbs.ptrbase = arrhead;
        bitbs.intbyte = 0;
        bitbs.intbit = 0;
        bitbs.intsize = 100;

        // nal header: type 5 (idr)
        bitwrite(&bitbs, 0x65, 8);

        // first_mb_in_slice: 0 (ue -> 1)
        bitwrite(&bitbs, 1, 1);
        // slice_type: 7 (i slice) (ue -> 0001000 -> 8? no, 7 is 00100)
        // type 7 (I) mapping: 7 -> 00001000
        bitwrite(&bitbs, 0, 4);
        bitwrite(&bitbs, 1, 1);
        bitwrite(&bitbs, 0, 3); // 000

        // pic_parameter_set_id: 0 (ue -> 1)
        bitwrite(&bitbs, 1, 1);
        // frame_num: intcnt % 16 (u4, log2_max... was 4)
        bitwrite(&bitbs, intcnt % 16, 4);
        // idr_pic_id: 0 (ue -> 1)
        bitwrite(&bitbs, 1, 1);

        // dec_ref_pic_marking (idr) -> no_output_of_prior_pics_flag=0, long_term_reference_flag=0
        bitwrite(&bitbs, 0, 1);
        bitwrite(&bitbs, 0, 1);

        // slice_qp_delta: 0 (se -> 1)
        bitwrite(&bitbs, 1, 1);

        h264start(filout);
        fwrite(arrhead, 1, bitbs.intbyte + 1, filout); // +1 to be safe if unaligned

        // macroblock loop
        // for baseline i-slice, we can use mb_type 25 (i_pcm)
        // i_pcm allows sending raw pixels.
        for (int mby = 0; mby < intheigh / 16; mby++) {
            for (int mbx = 0; mbx < intwidth / 16; mbx++) {
                // we need a fresh bitstream tracker for the mb header
                // actually we are writing raw bytes to file now for speed

                // header for i_pcm:
                // mb_type = 25. ue(25) -> 00000110011
                // we must bit-bang this byte-by-byte or use a buffer.
                // to mix bitstream and raw bytes, we need to flush bits.

                uint8_t arrmb[4];
                bitbs.ptrbase = arrmb;
                bitbs.intbyte = 0;
                bitbs.intbit = 0;
                bitbs.intsize = 4;

                // ue(25): 00000110011
                bitwrite(&bitbs, 0, 5);
                bitwrite(&bitbs, 1, 1);
                bitwrite(&bitbs, 1, 1);
                bitwrite(&bitbs, 0, 1);
                bitwrite(&bitbs, 0, 1);
                bitwrite(&bitbs, 1, 1);
                bitwrite(&bitbs, 1, 1);

                bitalign(&bitbs); // pcm alignment
                fwrite(arrmb, 1, bitbs.intbyte, filout);

                // write luma 16x16 (256 bytes)
                for (int y = 0; y < 16; y++) {
                   int off = (mby * 16 + y) * intwidth + (mbx * 16);
                   fwrite(&ptry[off], 1, 16, filout);
                }
                // write cb 8x8 (64 bytes)
                for (int y = 0; y < 8; y++) {
                   int off = (mby * 8 + y) * (intwidth / 2) + (mbx * 8);
                   fwrite(&ptru[off], 1, 8, filout);
                }
                // write cr 8x8 (64 bytes)
                for (int y = 0; y < 8; y++) {
                   int off = (mby * 8 + y) * (intwidth / 2) + (mbx * 8);
                   fwrite(&ptrv[off], 1, 8, filout);
                }
            }
        }

        // end of slice (nothing special for baseline pcm loop, just next start code)
        ioctl(intfd, VIDIOC_QBUF, &bufinfo);
        printf("."); fflush(stdout);
    }

    printf("\ndone\n");

    // cleanup
    ioctl(intfd, VIDIOC_STREAMOFF, &typbuf);
    fclose(filout);
    free(ptryuv);
    close(intfd);

    return 0;
}
