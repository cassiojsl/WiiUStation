/* stubs so covers_id.c links on a PC without libchdr or the app */
#include <stdlib.h>
#include <sys/stat.h>
#include <libchdr/chd.h>
int wiiu_mkdirs(const char *path) { return mkdir(path, 0755); }
chd_error chd_open(const char *f, int m, chd_file *p, chd_file **c) { (void)f; (void)m; (void)p; *c = NULL; return CHDERR_FILE_NOT_FOUND; }
const chd_header *chd_get_header(chd_file *c) { (void)c; return NULL; }
chd_error chd_read(chd_file *c, uint32_t h, void *b) { (void)c; (void)h; (void)b; return CHDERR_READ_ERROR; }
void chd_close(chd_file *c) { (void)c; }
