// macOS native NSApp.mainMenu bridge for Kova KitMenuBar (KOV-1784).
#import <Cocoa/Cocoa.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" {
typedef enum KovaMacMenuEntryKind : uint8_t { KOVA_MAC_MENU_ACTION = 0, KOVA_MAC_MENU_CHECKBOX = 1, KOVA_MAC_MENU_RADIO = 2, KOVA_MAC_MENU_SEPARATOR = 3, KOVA_MAC_MENU_SUBMENU = 4 } KovaMacMenuEntryKind;
typedef struct KovaMacMenuEntryC { uint64_t id, parent_id; uint8_t kind, modifiers, enabled, checked; uint32_t action_id; const char* label_utf8; size_t label_len; const char* key_equivalent_utf8; size_t key_equivalent_len; } KovaMacMenuEntryC;
typedef void (*KovaMacMenuActionCallback)(uint32_t action_id, void* user_data);
}

@interface KovaMenuBarActionTarget : NSObject <NSMenuItemValidation>
@property(nonatomic, assign) KovaMacMenuActionCallback callback;
@property(nonatomic, assign) void* userData;
- (void)kovaInvokeMenuAction:(NSMenuItem*)sender;
@end
@implementation KovaMenuBarActionTarget
- (void)kovaInvokeMenuAction:(NSMenuItem*)sender {
  if (!sender || !sender.enabled) return;
  const auto cb = self.callback; void* const ud = self.userData;
  const uint32_t aid = static_cast<uint32_t>(sender.tag);
  if (cb && aid != 0u) cb(aid, ud);
}
- (BOOL)validateMenuItem:(NSMenuItem*)m { return m ? m.enabled : NO; }
@end

namespace {
KovaMenuBarActionTarget* g_menu_bar_target = nil;
constexpr size_t kMaxMenuDepth = 32;
NSString* utf8_to_nsstring(const char* b, size_t n) {
  if (!b || n == 0) return @"";
  NSString* s = [[NSString alloc] initWithBytes:b length:n encoding:NSUTF8StringEncoding]; return s ? s : @"";
}
NSEventModifierFlags modifier_mask_from_kova(uint8_t m) noexcept {
  NSEventModifierFlags f = 0; if (m & 1u) f |= NSEventModifierFlagShift; if (m & 2u) f |= NSEventModifierFlagControl;
  if (m & 4u) f |= NSEventModifierFlagOption; if (m & 8u) f |= NSEventModifierFlagCommand; return f;
}
bool is_system_shortcut(uint32_t k, uint8_t m) noexcept {
  if (!(m & 8u)) return false; const uint8_t nm = m & 15u;
  if (nm == 8u && (k == 'q' || k == 'h' || k == 'm' || k == 9u || k == ' ' || k == '`')) return true;
  return (nm == 12u && k == 'h') || (nm == 10u && k == 'f') || (nm == 9u && (k == '3' || k == '4' || k == '5'));
}
NSString* normalize_key_equivalent(const char* b, size_t n, uint8_t mods) {
  if (!b || n == 0) return @""; std::string s(b, n);
  for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  if (s == "enter" || s == "return") s = "\r"; else if (s == "tab") s = "\t";
  else if (s == "backspace") s = "\x08"; else if (s == "escape" || s == "esc") s = "\x1b"; else if (s == "space") s = " ";
  return (s.size() == 1u && !is_system_shortcut(static_cast<uint8_t>(s[0]), mods)) ? utf8_to_nsstring(s.data(), 1u) : @"";
}
NSMenuItem* find_item_by_action_id(NSMenu* menu, uint32_t aid) {
  if (!menu || aid == 0u) return nil;
  for (NSMenuItem* it in menu.itemArray) {
    if (!it.isSeparatorItem && !it.hasSubmenu && static_cast<uint32_t>(it.tag) == aid) return it;
    if (it.hasSubmenu) if (NSMenuItem* f = find_item_by_action_id(it.submenu, aid)) return f;
  }
  return nil;
}
size_t update_items_by_action_id(NSMenu* menu, uint32_t aid, BOOL en, NSControlStateValue st) {
  if (!menu || aid == 0u) return 0u; size_t u = 0u;
  for (NSMenuItem* it in menu.itemArray) {
    if (!it.isSeparatorItem && !it.hasSubmenu && static_cast<uint32_t>(it.tag) == aid) { it.enabled = en; it.state = st; ++u; }
    else if (it.hasSubmenu) u += update_items_by_action_id(it.submenu, aid, en, st);
  }
  return u;
}
void build_menu_children(NSMenu* pm, uint64_t pid, const std::unordered_map<uint64_t, std::vector<const KovaMacMenuEntryC*>>& by_p,
    KovaMenuBarActionTarget* tgt, std::unordered_set<uint64_t>& chain, size_t depth) {
  auto it = by_p.find(pid); if (it == by_p.end()) return;
  for (const KovaMacMenuEntryC* e : it->second) {
    if (!e) continue;
    if (e->kind == KOVA_MAC_MENU_SEPARATOR) { if (pid != 0u) [pm addItem:[NSMenuItem separatorItem]]; continue; }
    NSString* title = utf8_to_nsstring(e->label_utf8, e->label_len);
    if (e->kind == KOVA_MAC_MENU_SUBMENU) {
      NSMenuItem* h = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""]; h.enabled = e->enabled != 0u;
      NSMenu* sub = [[NSMenu alloc] initWithTitle:title]; sub.autoenablesItems = NO;
      if (depth < kMaxMenuDepth && chain.insert(e->id).second) { build_menu_children(sub, e->id, by_p, tgt, chain, depth + 1u); chain.erase(e->id); }
      h.submenu = sub; [pm addItem:h]; continue;
    }
    NSString* ke = normalize_key_equivalent(e->key_equivalent_utf8, e->key_equivalent_len, e->modifiers);
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:@selector(kovaInvokeMenuAction:) keyEquivalent:ke];
    item.target = tgt; item.tag = static_cast<NSInteger>(e->action_id); item.enabled = e->enabled != 0u;
    if (ke.length > 0u) item.keyEquivalentModifierMask = modifier_mask_from_kova(e->modifiers);
    const bool chk = e->kind == KOVA_MAC_MENU_CHECKBOX || e->kind == KOVA_MAC_MENU_RADIO;
    item.state = (chk && e->checked != 0u) ? NSControlStateValueOn : NSControlStateValueOff; [pm addItem:item];
  }
}
}  // namespace

extern "C" {
int32_t kova_macos_menu_bar_sync(const KovaMacMenuEntryC* entries, size_t count, KovaMacMenuActionCallback cb, void* ud) noexcept {
  try { @try {
    if (![NSThread isMainThread]) return -1; if (count > 0 && !entries) return -2;
    std::unordered_set<uint64_t> seen; seen.reserve(count);
    std::unordered_map<uint64_t, std::vector<const KovaMacMenuEntryC*>> by_p; by_p.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      if (entries[i].id == 0u || entries[i].id == entries[i].parent_id || !seen.insert(entries[i].id).second) return -4;
      by_p[entries[i].parent_id].push_back(&entries[i]);
    }
    @autoreleasepool {
      [NSApplication sharedApplication];
      if (!g_menu_bar_target) g_menu_bar_target = [[KovaMenuBarActionTarget alloc] init];
      g_menu_bar_target.callback = cb; g_menu_bar_target.userData = ud;
      NSMenu* mm = [[NSMenu alloc] initWithTitle:@"MainMenu"]; mm.autoenablesItems = NO;
      NSMenu* old = NSApp.mainMenu; NSMenuItem* app = (old && old.itemArray.count > 0) ? old.itemArray.firstObject : nil;
      if (app && app.tag == 0 && app.hasSubmenu) { [old removeItemAtIndex:0]; [mm addItem:app]; }
      else { NSMenuItem* ph = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""]; ph.submenu = [[NSMenu alloc] initWithTitle:@""]; [mm addItem:ph]; }
      std::unordered_set<uint64_t> chain; build_menu_children(mm, 0u, by_p, g_menu_bar_target, chain, 0u); NSApp.mainMenu = mm;
    }
    return 0;
  } @catch (NSException*) { return -5; } } catch (...) { return -6; }
}
int32_t kova_macos_menu_bar_update_item_state(uint32_t aid, bool en, bool chk) noexcept {
  try { @try { if (![NSThread isMainThread]) return -1; @autoreleasepool { return update_items_by_action_id(NSApp.mainMenu, aid, en ? YES : NO, chk ? NSControlStateValueOn : NSControlStateValueOff) > 0u ? 0 : -3; } } @catch (NSException*) { return -5; } } catch (...) { return -6; }
}
bool kova_macos_menu_bar_dispatch_test_action(uint32_t aid) noexcept {
  try { @try { if (![NSThread isMainThread]) return false; @autoreleasepool { NSMenuItem* it = find_item_by_action_id(NSApp.mainMenu, aid); if (!it || !it.enabled || !g_menu_bar_target) return false; [g_menu_bar_target kovaInvokeMenuAction:it]; return true; } } @catch (NSException*) { return false; } } catch (...) { return false; }
}
void kova_macos_menu_bar_clear(void) noexcept {
  try { @try { if (![NSThread isMainThread]) return; @autoreleasepool { if (g_menu_bar_target) { g_menu_bar_target.callback = nullptr; g_menu_bar_target.userData = nullptr; g_menu_bar_target = nil; } NSApp.mainMenu = nil; } } @catch (NSException*) {} } catch (...) {}
}
}
