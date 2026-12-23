#include <kova/pal/kova_scene_pal.h>

int main(void) {
    KovaScene *scene = kova_scene_create(KOVA_SCENE_FLAG_SINGLE_ROOT);
    if (!scene) return 1;
    const int64_t key = kova_ui_hatch_publish((uintptr_t)scene, 1);
    const int64_t lease = kova_ui_hatch_acquire(key, 1);
    const bool resolved = kova_ui_hatch_resolve(lease, 1) == (uintptr_t)scene;
    const bool revoked = kova_ui_hatch_revoke(key) && !kova_ui_hatch_resolve(lease, 1);
    kova_ui_hatch_release(lease);
    kova_scene_destroy(scene);
    return resolved && revoked ? 0 : 2;
}
