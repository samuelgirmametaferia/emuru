/* rtc.wasm - the CMOS real-time clock, read by a driver outside the kernel.
 *
 * Run by the kernel's driver kit: private linear memory, a fuel budget, and
 * only the capabilities its index line declares (/system/drivers/index):
 *
 *     /system/drivers/rtc.wasm ports=0x70:2 clock
 *
 * The loader writes those tokens at address 512 ("EDRV" block). The driver
 * does the privileged part, reading the CMOS registers through the port
 * capability (index register at offset 0, data at offset 1), and hands the
 * raw registers to the kernel with CLOCK_SET, which validates and converts
 * them. If it fails, the kernel reads the CMOS itself, so a broken driver
 * cannot take the clock away.
 *
 * The ring-0 interpreter runs straight-line integer code (no branches,
 * loops, internal calls or globals), so everything here is inlined and
 * branch-free. Returns the kit status of CLOCK_SET (0 = accepted).
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

extern int emuru_submit(unsigned pointer);

#define INLINE static inline __attribute__((always_inline))

enum {
    OPCODE_PORT_READ8 = 2, OPCODE_PORT_WRITE8 = 3, OPCODE_CLOCK_SET = 18,
    TYPE_IO_PORT = 0x0100, TYPE_SYSTEM_CLOCK = 0x0404,
    OP_DEVICE_READ = 2, OP_DEVICE_WRITE = 3, OP_CLOCK_SET = 12,
};
#define RIGHT_DEVICE_READ (1ull << 1)
#define RIGHT_DEVICE_WRITE (1ull << 2)
#define RIGHT_CLOCK_SET (1ull << 11)

/* EDRV grant block: magic, version, then console / ports / clock tokens. */
#define GRANT_PORTS (*(volatile u64 *)(512 + 16))
#define GRANT_CLOCK (*(volatile u64 *)(512 + 24))

/* The 48-byte kit request descriptor (kernel/src/driver/README.md), filled
 * as whole 32/64-bit words: version|opcode, type|reserved, operation,
 * length, token, rights, address, value. */
static u32 req[12];
/* Second, minute, hour, day, month, year, status B, 0: the kit writes each
 * port byte straight into its slot, so no packing arithmetic is needed. */
static u8 regs[8];

INLINE int submit(u32 opcode, u32 type, u32 operation, u32 length, u64 token, u64 rights, u64 address, u64 value) {
    req[0] = 1 | opcode << 16;
    req[1] = type;
    req[2] = operation;
    req[3] = length;
    *(u64 *)&req[4] = token;
    *(u64 *)&req[6] = rights;
    *(u64 *)&req[8] = address;
    *(u64 *)&req[10] = value;
    return emuru_submit((unsigned)(unsigned long)req);
}

/* Select a CMOS register at offset 0; read its value from offset 1 into slot. */
INLINE void cmos(u32 reg, u32 slot) {
    submit(OPCODE_PORT_WRITE8, TYPE_IO_PORT, OP_DEVICE_WRITE, 1, GRANT_PORTS, RIGHT_DEVICE_WRITE, 0, reg);
    submit(OPCODE_PORT_READ8, TYPE_IO_PORT, OP_DEVICE_READ, 1, GRANT_PORTS, RIGHT_DEVICE_READ, 1,
           (u64)(unsigned long)&regs[slot]);
}

__attribute__((export_name("driver_main")))
int driver_main(void) {
    cmos(0x00, 0);
    cmos(0x02, 1);
    cmos(0x04, 2);
    cmos(0x07, 3);
    cmos(0x08, 4);
    cmos(0x09, 5);
    cmos(0x0b, 6);
    u64 packed = *(volatile u64 *)regs;
    return submit(OPCODE_CLOCK_SET, TYPE_SYSTEM_CLOCK, OP_CLOCK_SET, 0, GRANT_CLOCK, RIGHT_CLOCK_SET, 0, packed);
}
