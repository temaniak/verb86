/* Private instruction-order probe. The 68000 ISA implements the 68008's
   exception frames and supervisor/user stacks. No Musashi cycle count is
   used as a host, Z80 or HSP clock. */
#include "m68k.h"
#include <stdint.h>
#include <stdlib.h>

static m68ki_cpu_core *cpu;
static uint8_t *bus;
static int reset_vectors;
static unsigned ack_count;
static unsigned nominal_clocks;
static unsigned current_pc;
static unsigned first_bad_address, first_bad_pc;
static int bad_access;

struct BusEvent { unsigned pc, address, value, write; };
static struct BusEvent events[32];
static unsigned event_count;

static void observe(unsigned a, unsigned v, unsigned write) {
    if (event_count < 32)
        events[event_count++] = (struct BusEvent){current_pc, a, v, write};
}

static void bad(unsigned a) {
    if (!bad_access) { bad_access = 1; first_bad_address = a; first_bad_pc = current_pc; }
}

static int duart(unsigned a) {
    return (a >= 0x40000 && a < 0x40010) || (a >= 0x44000 && a < 0x44010);
}

static unsigned read8(unsigned a) {
    if (reset_vectors && a < 8) return bus[0x60000+a];
    if (a < 0x10000 || (a >= 0x20000 && a < 0x40000) || (a >= 0x60000 && a < 0xc0000))
        return bus[a];
    if ((a >= 0x48000 && a < 0x4a000) || (a >= 0x4c000 && a < 0x4e000)) {
        observe(a, bus[a], 0);
        return bus[a];
    }
    if (duart(a)) {
        observe(a, bus[a], 0);
        /* Boot reads the start/stop counter aliases in sequence. Neither
           returned byte is consumed before D0 is overwritten. */
        if ((a == 0x4000e && current_pc == 0x67192) ||
            (a == 0x4000f && current_pc == 0x67196)) {
            return 0;
        }
    }
    bad(a);
    return 0;
}

static void write8(unsigned a, unsigned v) {
    v &= 255;
    if (a < 0x10000) { bus[a] = (uint8_t)v; return; }
    if (duart(a)) { observe(a, v, 1); return; } /* write register is not its read alias */
    if ((a >= 0x48000 && a < 0x4a000) || (a >= 0x4c000 && a < 0x4e000) ||
        (a >= 0xc0015 && a <= 0xc0017)) {
        observe(a, v, 1);
        bus[a] = (uint8_t)v;
        return;
    }
    bad(a);
}

unsigned m68k_read_memory_8(m68ki_cpu_core *c, unsigned a) { return read8(a); }
unsigned m68k_read_memory_16(m68ki_cpu_core *c, unsigned a) {
    unsigned hi = read8(a);
    return hi << 8 | read8(a+1);
}
unsigned m68k_read_memory_32(m68ki_cpu_core *c, unsigned a) {
    unsigned hi = m68k_read_memory_16(c,a);
    return hi << 16 | m68k_read_memory_16(c,a+2);
}
unsigned m68k_read_immediate_16(m68ki_cpu_core *c, unsigned a) {return m68k_read_memory_16(c,a);}
unsigned m68k_read_immediate_32(m68ki_cpu_core *c, unsigned a) {return m68k_read_memory_32(c,a);}
unsigned m68k_read_pcrelative_8(m68ki_cpu_core *c, unsigned a) {return read8(a);}
unsigned m68k_read_pcrelative_16(m68ki_cpu_core *c, unsigned a) {return m68k_read_memory_16(c,a);}
unsigned m68k_read_pcrelative_32(m68ki_cpu_core *c, unsigned a) {return m68k_read_memory_32(c,a);}
void m68k_write_memory_8(m68ki_cpu_core *c, unsigned a, unsigned v) {write8(a,v);}
void m68k_write_memory_16(m68ki_cpu_core *c, unsigned a, unsigned v) {write8(a,v>>8); write8(a+1,v);}
void m68k_write_memory_32(m68ki_cpu_core *c, unsigned a, unsigned v) {
    m68k_write_memory_16(c,a,v>>16); m68k_write_memory_16(c,a+2,v);
}
void m68k_write_memory_32_pd(m68ki_cpu_core *c, unsigned a, unsigned v) {
    m68k_write_memory_16(c,a+2,v); m68k_write_memory_16(c,a,v>>16);
}

static int acknowledge(m68ki_cpu_core *c, int level) {
    if (level != 2) { bad(0xffffff); return M68K_INT_ACK_SPURIOUS; }
    ++ack_count;
    m68k_set_irq(c,0);
    return 66;
}

int hall_start(uint8_t *memory) {
    free(cpu);
    cpu = calloc(1,m68k_context_size());
    if (!cpu) return 0;
    bus = memory;
    ack_count = bad_access = event_count = 0;
    nominal_clocks = 0;
    m68k_init(cpu);
    m68k_set_cpu_type(cpu,M68K_CPU_TYPE_68000);
    m68k_set_int_ack_callback(cpu,acknowledge);
    reset_vectors = 1;
    m68k_pulse_reset(cpu);
    reset_vectors = 0;
    return 1;
}
unsigned hall_reg(unsigned n) {return m68k_get_reg(cpu,(m68k_register_t)n);}
void hall_reg_set(unsigned n, unsigned v) {m68k_set_reg(cpu,(m68k_register_t)n,v);}
void hall_irq2(void) {m68k_set_irq(cpu,2);}
unsigned hall_acks(void) {return ack_count;}
unsigned hall_bad(void) {return bad_access;}
unsigned hall_bad_address(void) {return first_bad_address;}
unsigned hall_bad_pc(void) {return first_bad_pc;}
unsigned hall_events(void) {return event_count;}
/* MC68000 instruction clock count for an explicitly conditional bench stimulus;
   this core does not provide MC68008 byte-bus or DTACK pin timing. */
unsigned hall_nominal_clocks(void) {return nominal_clocks;}
const struct BusEvent *hall_bus(void) {return events;}
unsigned hall_step(void) {
    event_count = 0;
    current_pc = hall_reg(M68K_REG_PC);
    nominal_clocks += m68k_execute(cpu,1);
    return hall_reg(M68K_REG_PC);
}
