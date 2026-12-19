// macOS native NSApp.mainMenu bridge for Kova KitMenuBar (KOV-1784).
// Synchronizes a flat MenuBarSpec snapshot into hierarchical NSMenu/NSMenuItem
// trees with keyEquivalent / keyEquivalentModifierMask and routes native clicks
// back to Kova via unified numeric action IDs.

#import <Cocoa/Cocoa.h>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

extern "C" {

typedef enum KovaMacMenuEntryKind : uint8_t {
  KOVA_MAC_MENU_ACTION = 0,
  KOVA_MAC_MENU_CHECKBOX = 1,
  KOVA_MAC_MENU_RADIO = 2,
  KOVA_MAC_MENU_SEPARATOR = 3,
  KOVA_MAC_MENU_SUBMENU = 4,
} KovaMacMenuEntryKind;

typedef struct KovaMacMenuEntryC {
  uint64_t id;
  uint64_t parent_id;
  uint8_t kind;
  uint8_t modifiers;  // 1=Shift, 2=Control, 4=Option, 8=Command
  uint8_t enabled;
  uint8_t checked;
  uint32_t action_id;
  const char* label_utf8;
  size_t label_len;
  const char* key_equivalent_utf8;
  size_t key_equivalent_len;
} KovaMacMenuEntryC;

typedef void (*KovaMacMenuActionCallback)(uint32_t action_id, void* user_data);

}  // extern "C"

@interface KovaMenuBarActionTarget : NSObject <NSMenuItemValidation>
@property(nonatomic, assign) KovaMacMenuActionCallback callback;
@property(nonatomic, assign) void* userData;
- (void)kovaInvokeMenuAction:(NSMenuItem*)sender;
@end

@implementation KovaMenuBarActionTarget

- (void)kovaInvokeMenuAction:(NSMenuItem*)sender {
  if (!sender || !sender.enabled || !self.callback) {
    return;
  }
  const uint32_t action_id = static_cast<uint32_t>(sender.tag);
  if (action_id != 0u) {
    self.callback(action_id, self.userData);
  }
}

- (BOOL)validateMenuItem:(NSMenuItem*)menuItem {
  return menuItem ? menuItem.enabled : NO;
}

@end

namespace {

KovaMenuBarActionTarget* g_menu_bar_target = nil;

NSString* utf8_to_nsstring(const char* bytes, size_t len) {
  if (!bytes || len == 0) {
    return @"";
  }
  NSString* s = [[NSString alloc] initWithBytes:bytes
                                         length:len
                                       encoding:NSUTF8StringEncoding];
  return s ? s : @"";
}

NSEventModifierFlags modifier_mask_from_kova(uint8_t mods) noexcept {
  NSEventModifierFlags flags = 0;
  if ((mods & 1u) != 0u) flags |= NSEventModifierFlagShift;
  if ((mods & 2u) != 0u) flags |= NSEventModifierFlagControl;
  if ((mods & 4u) != 0u) flags |= NSEventModifierFlagOption;
  if ((mods & 8u) != 0u) flags |= NSEventModifierFlagCommand;
  return flags;
}

NSMenuItem* find_item_by_action_id(NSMenu* menu, uint32_t action_id) {
  if (!menu || action_id == 0u) {
    return nil;
  }
  for (NSMenuItem* item in menu.itemArray) {
    if (!item.isSeparatorItem && !item.hasSubmenu &&
        static_cast<uint32_t>(item.tag) == action_id) {
      return item;
    }
    if (item.hasSubmenu) {
      NSMenuItem* found = find_item_by_action_id(item.submenu, action_id);
      if (found) {
        return found;
      }
    }
  }
  return nil;
}

void build_menu_children(
    NSMenu* parent_menu,
    uint64_t parent_id,
    const std::unordered_map<uint64_t, std::vector<const KovaMacMenuEntryC*>>& by_parent,
    KovaMenuBarActionTarget* target) {
  auto it = by_parent.find(parent_id);
  if (it == by_parent.end()) {
    return;
  }
  for (const KovaMacMenuEntryC* entry : it->second) {
    if (!entry) {
      continue;
    }
    if (entry->kind == KOVA_MAC_MENU_SEPARATOR) {
      if (parent_id != 0u) {
        [parent_menu addItem:[NSMenuItem separatorItem]];
      }
      continue;
    }

    NSString* title = utf8_to_nsstring(entry->label_utf8, entry->label_len);
    if (entry->kind == KOVA_MAC_MENU_SUBMENU) {
      NSMenuItem* holder = [[NSMenuItem alloc] initWithTitle:title
                                                      action:nil
                                               keyEquivalent:@""];
      holder.enabled = entry->enabled != 0u;
      NSMenu* sub = [[NSMenu alloc] initWithTitle:title];
      sub.autoenablesItems = NO;
      build_menu_children(sub, entry->id, by_parent, target);
      holder.submenu = sub;
      [parent_menu addItem:holder];
      continue;
    }

    NSString* key_eq = utf8_to_nsstring(entry->key_equivalent_utf8,
                                        entry->key_equivalent_len);
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title
                                                  action:@selector(kovaInvokeMenuAction:)
                                           keyEquivalent:key_eq];
    item.target = target;
    item.tag = static_cast<NSInteger>(entry->action_id);
    item.enabled = entry->enabled != 0u;
    item.keyEquivalentModifierMask = modifier_mask_from_kova(entry->modifiers);
    if (entry->kind == KOVA_MAC_MENU_CHECKBOX || entry->kind == KOVA_MAC_MENU_RADIO) {
      item.state = entry->checked != 0u ? NSControlStateValueOn : NSControlStateValueOff;
    } else {
      item.state = NSControlStateValueOff;
    }
    [parent_menu addItem:item];
  }
}

}  // namespace

extern "C" {

int32_t kova_macos_menu_bar_sync(
    const KovaMacMenuEntryC* entries,
    size_t count,
    KovaMacMenuActionCallback callback,
    void* user_data) {
  if (![NSThread isMainThread]) {
    return -1;
  }
  if (count > 0 && !entries) {
    return -2;
  }
  @autoreleasepool {
    [NSApplication sharedApplication];
    if (!g_menu_bar_target) {
      g_menu_bar_target = [[KovaMenuBarActionTarget alloc] init];
    }
    g_menu_bar_target.callback = callback;
    g_menu_bar_target.userData = user_data;

    std::unordered_map<uint64_t, std::vector<const KovaMacMenuEntryC*>> by_parent;
    by_parent.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      by_parent[entries[i].parent_id].push_back(&entries[i]);
    }

    NSMenu* main_menu = [[NSMenu alloc] initWithTitle:@"MainMenu"];
    main_menu.autoenablesItems = NO;
    build_menu_children(main_menu, 0u, by_parent, g_menu_bar_target);
    NSApp.mainMenu = main_menu;
  }
  return 0;
}

int32_t kova_macos_menu_bar_update_item_state(
    uint32_t action_id,
    bool enabled,
    bool checked) {
  if (![NSThread isMainThread]) {
    return -1;
  }
  @autoreleasepool {
    NSMenuItem* item = find_item_by_action_id(NSApp.mainMenu, action_id);
    if (!item) {
      return -3;
    }
    item.enabled = enabled ? YES : NO;
    item.state = checked ? NSControlStateValueOn : NSControlStateValueOff;
  }
  return 0;
}

bool kova_macos_menu_bar_dispatch_test_action(uint32_t action_id) {
  if (![NSThread isMainThread]) {
    return false;
  }
  @autoreleasepool {
    NSMenuItem* item = find_item_by_action_id(NSApp.mainMenu, action_id);
    if (!item || !item.enabled || !g_menu_bar_target) {
      return false;
    }
    [g_menu_bar_target kovaInvokeMenuAction:item];
    return true;
  }
}

void kova_macos_menu_bar_clear(void) {
  if (![NSThread isMainThread]) {
    return;
  }
  @autoreleasepool {
    if (g_menu_bar_target) {
      g_menu_bar_target.callback = nullptr;
      g_menu_bar_target.userData = nullptr;
      g_menu_bar_target = nil;
    }
    NSApp.mainMenu = nil;
  }
}

}  // extern "C"
