#include <stdint.h>

extern int32_t kova_run_state_snap_migration(
    const char* old_p, const char* new_p, const char* same_p,
    const char* old_lib, const char* new_lib);

int main(int argc, char** argv) {
    if (argc != 6) return 1;
    return (int)kova_run_state_snap_migration(argv[1], argv[2], argv[3], argv[4], argv[5]);
}
