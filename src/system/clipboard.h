#pragma once
#include "../kernel/types.h"

// the system clipboard, a shared text buffer in a fixed memory region with
// bounded copies. it also has a mime-aware store for clipboard and primary
// selection, plus a history ring.

class ClipboardManager {
public:
    // mime store bounds.
    static const uint32_t MAX_MIME       = 8;
    static const uint32_t MAX_MIME_NAME  = 64;
    static const uint32_t MAX_BLOB       = 16u * 1024u * 1024u;
    static const uint32_t MAX_HISTORY    = 25;
    static const uint32_t HISTORY_BYTES  = 24u * 1024u * 1024u;   // all history entries together
    static const uint32_t HISTORY_TEXT_MAX    = 1u << 20;         // a longer text is not kept
    static const uint32_t HISTORY_PICTURE_MAX = 8u << 20;
    static const int      MAX_PINNED     = 12;
    static const int      PREVIEW        = 200;

    // replace clipboard contents with s (copied, bounded to MAX_BLOB).
    // passing nullptr clears the clipboard.
    static void SetText(const char* s);
    // the same with a byte count, and marked secret: never enters the history
    static void SetSecretText(const char* s);
    // a picture on the clipboard (image/png), with a history entry
    static bool SetPng(const void* png, uint32_t len);

    // current clipboard text; never null - empty string when nothing is
    // stored. the buffer stays valid for a few more copies, then it is freed: a
    // consumer that writes slowly takes CopyData instead.
    static const char* GetText();

    // empty the clipboard.
    static void Clear();

    // lend the readers one short text without touching what is on the clipboard or its history
    // (the emoji picker). every read gives it until EndInsert() or the next real copy.
    static void BeginInsert(const char* s);
    static void EndInsert();

    // true when GetText() would return a non-empty string.
    static bool HasText();

    // byte length of the stored text (excluding the nul).
    static uint32_t Length();

    // mime-aware access. AddMime replaces one mime inside the current slot;
    // GetData aliases the three text mime spellings. CopyData returns a heap
    // copy the caller frees.
    static bool SetData(const char* mime, const void* data, uint32_t len);
    static const void* GetData(const char* mime, uint32_t* out_len);
    static bool CopyData(const char* mime, uint8_t** out, uint32_t* out_len);
    static bool CopyDataFor(bool primary, const char* mime, uint8_t** out, uint32_t* out_len);

    // primary selection (middle click). text only.
    static void SetPrimaryText(const char* s);
    static const char* GetPrimaryText();
    static bool HasPrimaryText();
    static uint32_t PrimaryLength();

    // batched replacement used by the wayland server while it pulls a new
    // selection: BeginReplace drops the old slot, AddMime fills it, and
    // CommitReplace publishes it (and optionally notifies the compositor).
    static void BeginReplace(bool primary);
    static bool AddMime(const char* mime, const void* data, uint32_t len);
    static bool AddMimeFor(bool primary, const char* mime, const void* data, uint32_t len);
    static void CommitReplace(bool primary, bool notify);

    // history: newest first. HistoryTextAt copies at most max-1 bytes plus a
    // nul and reports the full length. HistoryActivate puts an entry back on
    // the clipboard without adding a duplicate history record.
    static int  HistoryCount();
    static bool HistoryIsPicture(int index);
    static bool HistoryTextAt(int index, char* out, int max, uint32_t* out_len);
    static uint32_t HistorySerialAt(int index);
    static bool HistoryActivate(int index);
    // the history panel. the list is kernel memory only: nothing hands it to a program, and it is
    // gone after a restart, pinned entries too.
    struct HistoryInfo {
        uint32_t serial, len;
        bool picture, pinned;
        int  pic_w, pic_h;
        char preview[PREVIEW];     // the start of a text, newlines kept
    };
    static bool HistoryGet(int index, HistoryInfo* out);
    static bool HistoryContains(int index, const char* lower_needle);   // ascii case folded, first 64 kb
    static bool HistoryDelete(int index);
    static bool HistoryPin(int index, bool on);       // false: MAX_PINNED are already pinned
    static void HistoryClear(bool pinned_too);
    static bool HistoryCopyData(uint32_t serial, uint8_t** out, uint32_t* out_len);   // caller frees
    static void HistoryStats(int* entries, uint32_t* bytes, int* blobs);   // blobs: payloads alive
    // false = do not record now (the setting is off, a sign-in or approval screen is up)
    typedef bool (*GateFn)();
    static void SetHistoryGate(GateFn fn);

    // compositor hook: fired after a native copy changed the system selection.
    // never called with the clipboard lock held.
    typedef void (*ChangeHook)(bool primary);
    static void SetChangeHook(ChangeHook hook);

private:
    static char*    buffer;          // heap, nul terminated, sized to the text
    static uint32_t length;
    static void     RefreshTextViewLocked();   // caller holds the store lock
};

// end of file.
