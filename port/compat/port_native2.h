#ifndef PORT_NATIVE2_H
#define PORT_NATIVE2_H
/* Task 6.23 (docs/phase6/6.23-native-static-batches.md): record layouts of run setting native=2, shared by the game's emitters (TARGET_NATIVE) and the HAL.
 * A record lives in a side buffer of the game (not in the DMA packet buffer); the chain carries one tag with GFX_TAG_NATIVE (bit 20 of tag word 0) that points at it (REF, qwc = size / 16).
 * All sizes are multiples of 16 bytes. Words are 32 bit.
 *
 * N2_HDR  the qwords of the 46 qword VU header (VU qwords 0..45) that the programs read, by value.
 *   [0] type  [1] mask of VU qwords 0..31 (bit q)  [2] mask of VU qwords 32..45 (bit q - 32)  [3] the PRIM fields (bits 15..25 of P[3].y in bits 0..10, of P[4].y in bits 16..26): the only bits of the two
 *   GIF templates (qwords 3 and 4) that are read; then one qword per set mask bit, in ascending qword order.   16 + 16 n bytes
 * N2_MAT  a material / light group packet: [0] type  [1] flags (bit 0: spot group present, bit 1: point group present)  [2] [3] spare; then the 7 data qwords of the parallel group
 *   (VU qwords 46..52), 7 of the spot group (53..59) if flag 0, 7 of the point group (60..66) if flag 1.   16 + 112 k bytes
 * N2_DRAW one batch, 32 bytes:
 *   [0] type | form << 8 | order << 12 | edge << 16 | ncodes << 20
 *         form N2_F_PRESET: mesh packet + vertex list, both static data read in place (SetVUMeshDataP, SetVUMeshData types 128 / 130);
 *         form N2_F_GATHER: mesh packet + the vertex packet that SetVUVNData builds from the pointer table of the vertex prim (SetVUMeshData types 0 / 2);
 *         order 1: the vertex list comes first in the stream (SetVUMeshDataP types 18 / 50), 0: the mesh packet first;  edge = edge_check;  ncodes = number of MSCAL / MSCNT codes of the program start words (3, or 2 with edge)
 *   [1] mesh packet address   [2] its qwords | qwords of the vertex part << 16 (PRESET: the vertex list, GATHER: the vertex packet incl. the program start qword)
 *   [3] PRESET: vertex list address, GATHER: the vertex prim address   [4] MSCAL immediate (program start address / 8) | (GATHER: number of vertices) << 16
 *   [5] epoch (stamped by the hand-off)   [6] [7] shadow pointers of the lifetime check (test mode only)
 * N2_DRAW form N2_F_SKIN (task 6.25, native=3), 48 bytes: as the gather form, except [3] = the address of the vertex packet in the skin arena (2 header qwords, the vertices and normals, the program start qword: byte for byte what the
 *   game's packet would have held; N2D_VNQ counts the program start qword), valid until the end of the tick after the one it was made in (gfxq_skin_alloc), and
 *   [8] generation of the vertex data (a counter of the game, one per production of a mesh's vertices; draws with the same mesh and generation have the same vertices)  [9] EE address of the vertex prim (identity of the
 *   packet structure)  [10] [11] spare */
#define N2_HDR   0x10u
#define N2_MAT   0x11u
#define N2_DRAW  0x12u
#define N2_MATREF 0x13u         /* task 6.24: a material the render side already holds: [0] type [1] offset in the material mirror [2] bytes of the record [3] spare; 16 bytes */
#define N2M_ARENA (256u * 1024u)   /* the game's material store (sglight.c) and the render side's mirror of it have the same layout: a full N2_MAT record carries its arena offset in word 2 */
#define N2_F_PRESET 0u
#define N2_F_GATHER 1u
#define N2_F_SKIN 2u            /* task 6.25 (native=3): mesh packet (static, in place) + the vertex packet the game produced into the skin arena (HAL, gfxq_skin_alloc), 48 byte record, see below */
#define N2_DRAW_BYTES 32u
#define N2_SKIN_BYTES 48u
#define N2_HDR_FIXED 16u        /* bytes before the qwords of a header record */
#define N2D_FORM(w)   (((w)[0] >> 8) & 15u)
#define N2D_ORDER(w)  (((w)[0] >> 12) & 15u)
#define N2D_EDGE(w)   (((w)[0] >> 16) & 15u)
#define N2D_NCODES(w) (((w)[0] >> 20) & 15u)
#define N2D_MESHQ(w)  ((w)[2] & 0xffffu)
#define N2D_VNQ(w)    ((w)[2] >> 16)
#define N2D_IMM(w)    ((w)[4] & 0xffffu)
#define N2D_VNUM(w)   ((w)[4] >> 16)
#define N2D_EPOCH(w)  ((w)[5])
#define N2S_GEN(w)    ((w)[8])
#define N2S_VID(w)    ((w)[9])
#define N2_MAT_FIXED 16u
/* task 6.24 (nbatch=1): a header record with bit 8 of word 0 set is a DELTA: [1] [2] the masks of the qwords the header has (as before), [3] the PRIM fields, [4] [5] the masks of the qwords carried
 * (a subset: the others are equal to what the last header record had for that qword, the render side keeps them), [6] [7] spare, then one qword per set bit of [4] [5]. 32 + 16 n bytes.
 * Every header record, plain or delta, updates the mirror of both sides for the qwords in its mask. */
#define N2_REC_BYTES_REF 16u
#define N2_HDR_DELTA 0x100u
#define N2_HDRD_FIXED 32u
#define N2_REC_BYTES(w) (((w)[0] & 0xffu) == N2_HDR ? ((((w)[0] & N2_HDR_DELTA) ? N2_HDRD_FIXED + 16u * (unsigned)(__builtin_popcount((w)[4]) + __builtin_popcount((w)[5])) \
                                                                                  : N2_HDR_FIXED + 16u * (unsigned)(__builtin_popcount((w)[1]) + __builtin_popcount((w)[2])))) : \
                         ((w)[0] & 0xffu) == N2_MAT ? N2_MAT_FIXED + 112u * (1u + ((w)[1] & 1u) + (((w)[1] >> 1) & 1u)) : \
                         ((w)[0] & 0xffu) == N2_MATREF ? 16u : (N2D_FORM(w) == N2_F_SKIN ? N2_SKIN_BYTES : N2_DRAW_BYTES))
/* game side (sgdma.c): the side buffer, the tag */
int port_n2_active(void);                                         /* native >= 2 */
int port_n3_active(void);                                         /* task 6.25: native = 3: skinned / morphed meshes as records over the skin arena */
int port_n3_verify(void);                                         /* ... and the old work is done as well, the vertex bytes compared (ZERO_NATIVE_VERIFY) */
unsigned char *gfxq_skin_alloc(unsigned bytes);                   /* HAL: room for the vertex packet of one mesh (16 byte aligned, valid until the render side has finished the tick after the current one); NULL = use the old packets */
extern unsigned gfx_build_tick;                                   /* the interval the game is building now (the tick marker that will end it) */
extern unsigned port_vol_gen;                                     /* bumped by every writer of memory registered with gfxq_volatile (mime.c) */
int port_n2_batch(void);                                          /* task 6.24: run setting nbatch (default 1 with native=2): one tag per run of records, material references, delta headers; 2 = also check the classifier shortcut */
extern unsigned port_n2_reset;                                    /* game side: bumped when the render side's mirrors (material store, header qwords) can no longer be trusted */                                         /* run setting native=2 */
void N2Poll(void);                                                /* task 6.24: notices a reset of the render side (port_n2_reset) */
void *N2Alloc(unsigned bytes);                                    /* room for a record in the side buffer, NULL = use the old packets */
void N2Commit(void *rec, unsigned bytes, int slots, int bufqw, int ctr);   /* the tag(s) and the buffer counters of the packet(s) the record replaces; ctr: 0 hdr, 1 mat, 2 draw preset form, 3 draw gather form */
#endif
