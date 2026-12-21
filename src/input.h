/**
 * The input module: how one host key event becomes the key codes Flash's AVM1
 * semantics ask for. It lives beside the core, audio and rendering modules
 * because a key event is a runtime concern, not a movie or a session detail:
 * the display surface, the worker protocol, a recorded replay and the AVM1
 * opcode layer all meet the same translation, and the translation is where
 * the two Flash code spaces are kept apart.
 *
 * A `keyPress` button condition and `Key.isDown` do NOT share a code space, so
 * the module answers both rather than conflating them:
 *
 *  - `buttonCode` is the `CondKeyPress` code a button traps. The reference's
 *    `ButtonKeyCode` (core/src/events.rs:684) numbers the navigation keys 1..19
 *    (Left 1, Right 2, Home 3, End 4, Insert 5, Delete 6, Backspace 8, Return
 *    13, Up 14, Down 15, PgUp 16, PgDown 17, Tab 18, Escape 19) and then follows
 *    ASCII 32..126 CASE-SENSITIVELY, so `keyPress w` traps 119 and `keyPress W`
 *    traps 87.
 *  - `legacyCode` is what `Key.isDown`/`Key.getCode` answer with. The reference's
 *    `KeyCode` (core/src/events.rs:526-600) numbers the arrows 37/38/39/40 and
 *    uppercases ASCII letters, so `Key.isDown(38)` is UP while a `keyPress`
 *    button traps 14 for the same key.
 *
 * The host side is deliberately not part of either space. A host event names a
 * key's IDENTITY, and each host spells that identity in its own way:
 *
 *  - a portable token (`LEFT`, `SPACE`, or the single character it types) is
 *    what the probe routes and a hand-authored replay use, and it is the
 *    vocabulary the SWF spec itself documents for `CondKeyPress`
 *    (docs/swf-spec-19.txt:5501-5522),
 *  - the GUI sends the printable character from `QKeyEvent::text()` as the
 *    `key:` token, so a lowercase key like `z` remains lowercase for
 *    case-sensitive `keyPress` traps. It sends EditText contents separately as
 *    `text:`; a key with no printable text sends Qt's numeric `key()` value.
 *    Qt keeps custom keys at 0x01000000 and above so they never clash with a
 *    Unicode value (debug-tmp/QtReference/qnamespace.h:661-663), and the shared
 *    decoder maps typed letters to uppercase `legacyCode` values for
 *    `Key.isDown` while retaining the typed case in `buttonCode`.
 */
#pragma once

#include <QString>
#include <QSet>

namespace nsr {

/** One host key event, resolved into every code space the runtime asks for. */
struct FlashKey {
    int buttonCode = 0; // `CondKeyPress` code, 0 when the key traps nothing
    int legacyCode = 0; // `Key.isDown`/`Key.getCode` code, 0 when it answers nothing
    int codepoint = 0;  // the character the key types, 0 when it types none
};

/** Decode the text after `key:`: a portable token, or Qt's numeric host code. */
FlashKey decodeHostKey(const QString &payload);

/** The pressed-key state `Key.isDown` reads, keyed by `legacyCode`. */
class InputState {
public:
    void press(const FlashKey &key);
    void release(const FlashKey &key);
    bool isDown(int legacyCode) const;
    void clear();
    QSet<int> pressedCodes() const;

private:
    QSet<int> mPressed;
};

} // namespace nsr
