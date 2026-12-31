// The system secret store on macOS and iOS: generic passwords in the user's Keychain, one item per secret
// (service = the application, account = the secret's name). Values never leave this file except to the caller.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include "deckhand/core/secret_store.hpp"

namespace deckhand {

namespace {

CFStringRef cf_string(const std::string& s) {
  return CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(s.data()), static_cast<CFIndex>(s.size()),
                                 kCFStringEncodingUTF8, false);
}

std::string status_text(OSStatus st) {
  std::string out = "Keychain error " + std::to_string(static_cast<int>(st));
  if (CFStringRef msg = SecCopyErrorMessageString(st, nullptr)) {
    char buf[256];
    if (CFStringGetCString(msg, buf, sizeof buf, kCFStringEncodingUTF8)) out += std::string(": ") + buf;
    CFRelease(msg);
  }
  return out;
}

class KeychainStore final : public SecretStore {
 public:
  explicit KeychainStore(std::string service) : service_(std::move(service)) {}
  bool available() const override { return true; }

  bool set(const std::string& name, const std::string& value, std::string* error) override {
    CFMutableDictionaryRef q = query(name);
    if (!q) return fail(error, "out of memory");
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(value.data()), static_cast<CFIndex>(value.size()));
    CFMutableDictionaryRef change = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(change, kSecValueData, data);
    OSStatus st = SecItemUpdate(q, change);
    if (st == errSecItemNotFound) {
      CFDictionarySetValue(q, kSecValueData, data);
      st = SecItemAdd(q, nullptr);
    }
    CFRelease(change);
    CFRelease(data);
    CFRelease(q);
    if (st != errSecSuccess) return fail(error, status_text(st));
    return true;
  }

  std::optional<std::string> get(const std::string& name) override {
    CFMutableDictionaryRef q = query(name);
    if (!q) return std::nullopt;
    CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    CFTypeRef found = nullptr;
    const OSStatus st = SecItemCopyMatching(q, &found);
    CFRelease(q);
    if (st != errSecSuccess || !found) return std::nullopt;
    std::optional<std::string> out;
    if (CFGetTypeID(found) == CFDataGetTypeID()) {
      const CFDataRef d = static_cast<CFDataRef>(found);
      out = std::string(reinterpret_cast<const char*>(CFDataGetBytePtr(d)), static_cast<std::size_t>(CFDataGetLength(d)));
    }
    CFRelease(found);
    return out;
  }

  bool has(const std::string& name) override {  // asks for the item without its data
    CFMutableDictionaryRef q = query(name);
    if (!q) return false;
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    const OSStatus st = SecItemCopyMatching(q, nullptr);
    CFRelease(q);
    return st == errSecSuccess;
  }

  bool erase(const std::string& name) override {
    CFMutableDictionaryRef q = query(name);
    if (!q) return false;
    const OSStatus st = SecItemDelete(q);
    CFRelease(q);
    return st == errSecSuccess || st == errSecItemNotFound;
  }

 private:
  static bool fail(std::string* error, const std::string& text) {
    if (error) *error = text;
    return false;
  }
  CFMutableDictionaryRef query(const std::string& name) const {
    CFMutableDictionaryRef q = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!q) return nullptr;
    CFStringRef service = cf_string(service_), account = cf_string(name);
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    if (service) CFDictionarySetValue(q, kSecAttrService, service);
    if (account) CFDictionarySetValue(q, kSecAttrAccount, account);
    if (service) CFRelease(service);
    if (account) CFRelease(account);
    return q;
  }
  std::string service_;
};

}  // namespace

std::shared_ptr<SecretStore> make_system_secret_store(const std::string& service) { return std::make_shared<KeychainStore>(service); }

}  // namespace deckhand
