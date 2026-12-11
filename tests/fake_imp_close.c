/* Stands in for libimp: a shared library that closes a zeroed field. */
#include <unistd.h>
static struct {
  int event_fd;
} missing_channel[8];
void fake_imp_destroy_missing_channel(void) {
  close(missing_channel[3].event_fd);
}
