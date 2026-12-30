#ifndef PSX_H8_H
#define PSX_H8_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Clean-room Hitachi H8/3002 (H8/300H) sound sub-CPU core for Namco System 12. */

int  psx_h8_init(const char *rom_path, uint8_t *shared_ram_64k);
void psx_h8_step_cycles(int cycles);
void psx_h8_vblank_irq(void);
void psx_h8_get_stats(uint64_t *insns, uint32_t *c352_writes, uint32_t *unimpl_count);
uint32_t psx_h8_get_pc(void);
int  psx_h8_is_active(void);
void psx_h8_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* PSX_H8_H */
