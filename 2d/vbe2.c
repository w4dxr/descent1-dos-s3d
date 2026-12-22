#include <i86.h>
#include <string.h>

#pragma pack(1)
typedef struct {
    unsigned long edi, esi, ebp, reserved;
    unsigned long ebx, edx, ecx, eax;
    unsigned short flags, es, ds, fs, gs, ip, cs, sp, ss;
} dpmi_rm_regs;
#pragma pack()

static unsigned char *vbe2_lfb_ptr = 0;
static unsigned short vbe2_lfb_pitch = 0;

/* Returns 0 on success and populates *out_ptr and *out_pitch, or non-zero on failure */
int vbe2_set_lfb_mode(int mode, unsigned char **out_ptr, int *out_pitch)
{
    union REGS r;
    struct SREGS sr;
    dpmi_rm_regs rm;
    unsigned short rm_seg, rm_sel;
    unsigned char *info;
    unsigned short attrs, pitch, w, h;
    unsigned char bpp;
    unsigned long phys_addr, fb_size, lin_addr;
    /* 1. Allocate 256-byte (16-paragraph) conventional DOS memory block for ModeInfoBlock */
    memset(&r, 0, sizeof(r));
    r.w.ax = 0x0100;
    r.w.bx = 16;
    int386(0x31, &r, &r);
    if (r.w.cflag) return 7;
    rm_seg = r.w.ax;
    rm_sel = r.w.dx;
    info = (unsigned char *)((unsigned long)rm_seg << 4);
    memset(info, 0, 256);

    /* 2. Query VBE Mode Info (INT 10h, AX=0x4F01, CX=mode, ES:DI=rm_seg:0) */
    memset(&rm, 0, sizeof(rm));
    rm.eax = 0x4F01;
    rm.ecx = (unsigned long)mode;
    rm.es  = rm_seg;
    rm.edi = 0;

    memset(&r, 0, sizeof(r));
    segread(&sr);
    r.w.ax = 0x0300;
    r.h.bl = 0x10;
    r.h.bh = 0;
    r.w.cx = 0;
    sr.es  = FP_SEG(&rm);
    r.x.edi = FP_OFF(&rm);
    int386x(0x31, &r, &r, &sr);

    if (r.w.cflag || (rm.eax & 0xFFFF) != 0x004F) {
        r.w.ax = 0x0101; r.w.dx = rm_sel; int386(0x31, &r, &r);
        return 4;
    }

    /* Read VBE 2.0 ModeInfoBlock fields by exact byte offset */
    attrs     = *(unsigned short *)(info + 0x00);
    pitch     = *(unsigned short *)(info + 0x10);
    w         = *(unsigned short *)(info + 0x12);
    h         = *(unsigned short *)(info + 0x14);
    bpp       = *(unsigned char  *)(info + 0x19);
    phys_addr = *(unsigned long  *)(info + 0x28);

    /* Free DOS memory block */
    memset(&r, 0, sizeof(r));
    r.w.ax = 0x0101;
    r.w.dx = rm_sel;
    int386(0x31, &r, &r);

    /* Require mode supported (bit 0) + LFB supported (bit 7) + valid PhysBasePtr */
    if (!(attrs & 0x0001) || !(attrs & 0x0080) || phys_addr == 0) {
        return 4;
    }

    if (pitch == 0) pitch = w * ((bpp + 7) / 8);
    fb_size = (unsigned long)pitch * (unsigned long)h * 2UL;
    if (fb_size < 0x200000UL) fb_size = 0x200000UL;
    /* 3. Map physical framebuffer address into linear memory via DPMI 0x0800 */
    memset(&r, 0, sizeof(r));
    r.w.ax = 0x0800;
    r.w.bx = (unsigned short)(phys_addr >> 16);
    r.w.cx = (unsigned short)(phys_addr & 0xFFFF);
    r.w.si = (unsigned short)(fb_size >> 16);
    r.w.di = (unsigned short)(fb_size & 0xFFFF);
    int386(0x31, &r, &r);
    if (r.w.cflag) return 8;

    lin_addr = ((unsigned long)r.w.bx << 16) | (unsigned long)r.w.cx;
    /* 4. Set VBE mode with bit 14 (0x4000) for Linear Framebuffer */
    memset(&rm, 0, sizeof(rm));
    rm.eax = 0x4F02;
    rm.ebx = (unsigned long)(mode | 0x4000);

    memset(&r, 0, sizeof(r));
    segread(&sr);
    r.w.ax = 0x0300;
    r.h.bl = 0x10;
    r.h.bh = 0;
    r.w.cx = 0;
    sr.es  = FP_SEG(&rm);
    r.x.edi = FP_OFF(&rm);
    int386x(0x31, &r, &r, &sr);

    if (r.w.cflag || (rm.eax & 0xFFFF) != 0x004F) {
        return 6;
    }

    vbe2_lfb_ptr = (unsigned char *)lin_addr;
    vbe2_lfb_pitch = pitch;
    if (out_ptr)   *out_ptr = vbe2_lfb_ptr;
    if (out_pitch) *out_pitch = (int)vbe2_lfb_pitch;
    return 0;
}
