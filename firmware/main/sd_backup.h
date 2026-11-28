/* sd_backup.h - THE SD CARD PAGE's work (render.h PT_SD_CARD: the FNK0115 and the CrowPanel P4): the board's tanks to a
 * card and back. The card is used at BOOT only, right after NVS comes up and before anything reads the save (the CrowPanel's
 * card and its C6 share one SDMMC host: the card is mounted before Wi-Fi or never). The page's button saves the tank and
 * asks for a restart; the boot does the visit and goes on as a normal boot, with what it read if it was an import.
 *
 * WHAT TRAVELS: the NVS namespaces "tank" (the save, the tank's blobs, the board's settings - not its "net*" keys, the
 * network's state), "frame" (the shelf's frame: the tank on the glass, the carry, a swap's journal) and "adv" (the touch
 * map, the battery size - read back only on the same board's world), and every written 4 KB sector of the shelf's area of
 * `storage` (the tanks on the shelf, the visitor book). NEVER the Wi-Fi networks (NVS "wifi"), the C6's record ("radio"),
 * the battery history ("bat") or `storage`'s first 64 KB (the NVS rescue copy: a raw NVS image, the Wi-Fi password in it).
 *
 * THE FILE: /sd/PTANK/TANK.PTB (8.3 names: FATFS without long names). An import first writes the board as it is to
 * /sd/PTANK/BEFORE.PTB, checks the whole of TANK.PTB (its CRC, every record in bounds, the world's size), and only then
 * writes; a write that fails half way puts BEFORE.PTB back. */
#ifndef SD_BACKUP_H
#define SD_BACKUP_H
#include <stdbool.h>
enum { SDB_EXPORT = 1, SDB_IMPORT = 2 };
void sd_backup_request(int op);       /* the flag (RTC memory), then a restart: the tank must be saved first */
void sd_backup_boot(void);            /* right after nvs_start: the visit asked for, if any (clears the flag) */
const char *sd_backup_note(void);     /* the last visit's line for the page ("" none): kept through restarts, not a power-off */
#endif
