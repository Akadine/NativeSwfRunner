/**
 * See src/input.h: one host key event, two Flash code spaces.
 */
#include "input.h"

#include <algorithm>
#include <string_view>

namespace nsr {

/** A named key's code in each space; 0 means "this key has no code there". */
struct KeyCodes {
    int buttonCode;
    int legacyCode;
    // The character the key types, for the `TextInput` event the reference's
    // probe worker pairs with printable keys (`core/src/input.rs:481` answers
    // `LogicalKey::Character(' ')` with `KeyCode::SPACE`, and the worker
    // (core/examples/avm1_debug_worker.rs:582-591) emits `TextInput` for a
    // printable descriptor on press AND release). Only SPACE types among the
    // spec's named trap keys, so the other entries keep the default 0.
    int typedCode = 0;
};

/**
 * The named keys a `keyPress` condition can trap, in the order the SWF spec
 * lists them (docs/swf-spec-19.txt:5501-5522). The two columns come from the
 * reference's own enums, `ButtonKeyCode` (core/src/events.rs:684) for the
 * condition and `KeyCode` (core/src/events.rs:526-600) for `Key.isDown`, and
 * they disagree for every one of these keys.
 */
static const std::pair<std::string_view, KeyCodes> namedKeys[] = {
    {"LEFT", {1, 37}},       {"RIGHT", {2, 39}},      {"HOME", {3, 36}},
    {"END", {4, 35}},        {"INSERT", {5, 45}},     {"DELETE", {6, 46}},
    {"BACKSPACE", {8, 8}},   {"RETURN", {13, 13}},    {"UP", {14, 38}},
    {"DOWN", {15, 40}},      {"PGUP", {16, 33}},      {"PGDOWN", {17, 34}},
    {"TAB", {18, 9}},        {"ESCAPE", {19, 27}},
    // The spec's 32 is a typed space rather than a named key, so it carries a
    // character as well; `SPACE` is only the readable spelling of that space.
    {"SPACE", {32, 32, 32}},
    // Numpad aliases: most programs treat the numpad as the navigation keys it
    // draws (the reference's map_to_key_code_logical answers Named(End/Home/
    // PageUp/PageDown/Arrow*) with those codes regardless of KeyLocation, and
    // does not model numpad-vs-top-row location), so `num1`..`num9` answer as
    // End/Down/PageDown/Left/-/Right/Home/Up/PageUp. `num5` has no code. A
    // single digit decodes earlier as the typed character, so `key:1` stays 49.
    {"NUM1", {4, 35}},      {"NUM2", {15, 40}},     {"NUM3", {17, 34}},
    {"NUM4", {1, 37}},      {"NUM6", {2, 39}},      {"NUM7", {3, 36}},
    {"NUM8", {14, 38}},     {"NUM9", {16, 33}},
};

static FlashKey namedKeyFor(const QString &name) {
    for (const auto &[key, codes] : namedKeys)
        if (name.compare(QString::fromLatin1(key.data(), qsizetype(key.size())),
                         Qt::CaseInsensitive) == 0)
            return FlashKey{codes.buttonCode, codes.legacyCode, codes.typedCode};
    return {};
}

/**
 * A typed character answers case-sensitively in the `keyPress` space, which is
 * what the spec's "the key event that is trapped is composite--it takes into
 * account the effect of the Shift key" sentence needs. The `Key.isDown` space
 * uppercases ASCII letters because the reference's `map_character_to_key_code`
 * (core/src/input.rs:563) says those codes "have the same numerical value as
 * uppercase characters".
 */
static FlashKey characterKeyFor(int code) {
    if (code < 32 || code > 126)
        return {};
    const auto legacy = (code >= 'a' && code <= 'z') ? code - ('a' - 'A') : code;
    return FlashKey{code, legacy, code};
}

static FlashKey qtHostKeyFor(int code) {
    // Qt keeps its custom keys at 0x01000000 and above precisely so that they
    // never clash with a Unicode value (debug-tmp/QtReference/qnamespace.h:661-663:
    // "we start our custom keys at 0x01000000 to not clash with the Unicode
    // values"), so the bit decides and an uppercase letter is as readable as a
    // lowercase one.
    if ((code & 0x01000000) == 0)
        return characterKeyFor(code);
    switch (code) {
    case 0x01000000: return FlashKey{19, 27, 0}; // Qt::Key_Escape
    case 0x01000001: return FlashKey{18, 9, 0};  // Qt::Key_Tab
    case 0x01000003: return FlashKey{8, 8, 0};   // Qt::Key_Backspace
    case 0x01000004:
    case 0x01000005: return FlashKey{13, 13, 0}; // Qt::Key_Return / Qt::Key_Enter
    case 0x01000006: return FlashKey{5, 45, 0};  // Qt::Key_Insert
    case 0x01000007: return FlashKey{6, 46, 0};  // Qt::Key_Delete
    case 0x01000010: return FlashKey{3, 36, 0};  // Qt::Key_Home
    case 0x01000011: return FlashKey{4, 35, 0};  // Qt::Key_End
    case 0x01000012: return FlashKey{1, 37, 0};  // Qt::Key_Left
    case 0x01000013: return FlashKey{14, 38, 0}; // Qt::Key_Up
    case 0x01000014: return FlashKey{2, 39, 0};  // Qt::Key_Right
    case 0x01000015: return FlashKey{15, 40, 0}; // Qt::Key_Down
    case 0x01000016: return FlashKey{16, 33, 0}; // Qt::Key_PageUp
    case 0x01000017: return FlashKey{17, 34, 0}; // Qt::Key_PageDown
    default: return {};
    }
}

FlashKey decodeHostKey(const QString &payload) {
    const auto text = payload.trimmed();
    if (text.size() == 1)
        return characterKeyFor(text[0].unicode());
    if (!text.isEmpty() &&
        std::all_of(text.cbegin(), text.cend(), [](QChar c) { return c >= '0' && c <= '9'; }))
        return qtHostKeyFor(text.toInt());
    return namedKeyFor(text);
}

void InputState::press(const FlashKey &key) {
    if (key.legacyCode)
        mPressed.insert(key.legacyCode);
}

void InputState::release(const FlashKey &key) {
    if (key.legacyCode)
        mPressed.remove(key.legacyCode);
}

bool InputState::isDown(int legacyCode) const {
    return legacyCode != 0 && mPressed.contains(legacyCode);
}

void InputState::clear() { mPressed.clear(); }

QSet<int> InputState::pressedCodes() const { return mPressed; }

} // namespace nsr
