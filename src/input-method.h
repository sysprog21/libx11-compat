#ifndef INPUTMETHOD_H
#define INPUTMETHOD_H

#include "X11/Xlib.h"
#include "window.h"

struct _XIM {
    Display *display;
    char *locale;
    XIC contexts;
    Bool closing; /* Guards reentry from XCloseIM preedit callbacks. */
};

typedef struct CompatFontSet {
    Display *display;
    XFontStruct *font;
    XFontStruct *fontStructList[1];
    char *fontNameList[1];
    char *baseName;
    char *locale;
    XFontSetExtents extents;
} CompatFontSet;
#define GET_FONT_SET(fontSet) ((CompatFontSet *) (fontSet))

/* One committed IM string awaiting a lookup. SDL can deliver several commits in
 * a burst that all get converted to keycode==0 KeyPress events before the
 * client looks any up, and event scans (XCheckWindowEvent and friends) can
 * deliver those events out of order. Each commit therefore carries a unique id
 * that the synthetic KeyPress stores in xkey.subwindow, so the lookup retrieves
 * its own commit by id regardless of delivery order rather than relying on a
 * queue.
 */
typedef struct PendingCommit {
    unsigned long id;
    XIM owner;
    char *text;
    struct PendingCommit *next;
} PendingCommit;

typedef struct _XIC {
    Display *display;
    XIM im;
    XIC next;
    XIMStyle style;
    Window client;
    Window focus;
    XFontSet fontSet;
    SDL_Rect *inputRect;
    unsigned long eventFilter;
    unsigned long preeditForeground;
    unsigned long preeditBackground;
    Bool hasPreeditBackground;
    unsigned long statusForeground;
    unsigned long statusBackground;
    XIMCallback preeditStartCallback;
    XIMCallback preeditDoneCallback;
    XIMCallback preeditDrawCallback;
    XIMCallback preeditCaretCallback;
    Bool hasPreeditStartCallback;
    Bool hasPreeditDoneCallback;
    Bool hasPreeditDrawCallback;
    Bool hasPreeditCaretCallback;
    char *preeditText;
    Bool preeditActive;
    int preeditLength;

    /* Library-owned child window the non-callback preedit styles draw into,
     * plus the client window it currently hangs off. Never the client's own
     * drawable: see drawInternalPreedit.
     */
    Window preeditWindow;
    Window preeditParent;
    SDL_Rect preeditRect;
    XFontStruct *preeditFont;
    Bool preeditFontResolved;
    Bool destroying;
} _XIC;
#define GET_XIC_STRUCT(inputConnection) ((_XIC *) inputConnection)

#define XIMUndefined 0x0000L
#define defaultLocaleModifierList "DEFAULT"

/* The styles XCreateIC accepts and XGetIMValues advertises must be the same
 * set, otherwise a client that queries XNQueryInputStyle never selects a style
 * that actually works. Area and Position are served by the internal over-the-
 * spot renderer; Callbacks by the client's own draw callbacks.
 */
static const XIMStyle SUPPORTED_STYLES[] = {
    XIMPreeditArea | XIMStatusNothing,      XIMPreeditArea | XIMStatusNone,
    XIMPreeditPosition | XIMStatusNothing,  XIMPreeditPosition | XIMStatusNone,
    XIMPreeditCallbacks | XIMStatusNothing, XIMPreeditCallbacks | XIMStatusNone,
    XIMPreeditNothing | XIMStatusNothing,   XIMPreeditNothing | XIMStatusNone,
    XIMPreeditNone | XIMStatusNothing,      XIMPreeditNone | XIMStatusNone};
static const XIMStyles supportedStyles = {
    sizeof(SUPPORTED_STYLES) / sizeof(SUPPORTED_STYLES[0]),
    (XIMStyle *) &SUPPORTED_STYLES[0],
};

unsigned long inputMethodCommitText(char *text, XIM owner);
void inputMethodReset(void);
Bool inputMethodHasFocusedIC(void);
Bool inputMethodHasActiveTextInput(void);

/* The method the text in event, or the commit of its key, belongs to: that of
 * the IC taking text, or of one focus left after the event was queued. NULL
 * when no method is waiting for it.
 */
XIM inputMethodTextOwner(const SDL_Event *event);

/* True when host text input runs for a method on the window, so SDL made text
 * for the keys typed in it: the input method owns its text keys, and they are
 * not delivered. SDL2 text input is application-wide, SDL3's is per window.
 */
Bool inputMethodOwnsKeysOf(Uint32 windowId);
Bool inputMethodHasActivePreedit(void);
void inputMethodStopHostTextInput(void);

/* Apply a start, move or stop of host text input that waited for the keydowns
 * SDL had already generated. Cheap when nothing waits. Called after every
 * keydown conversion; runs on the main event thread.
 */
void inputMethodSettleTextInput(void);

/* True while a keydown SDL generated has not been converted yet, in a batch
 * already drained or in SDL's queue.
 */
Bool inputMethodKeydownAwaitsConversion(void);
void inputMethodStartTextInputOnFocus(Uint32 windowId);
void inputMethodStartTextInputOnKey(Uint32 windowId);
void inputMethodUnsetFocus(XIC inputConnection);

/* caret is the insertion index within the preedit, in UTF-8 characters, as
 * reported by SDL_TextEditingEvent.start. It is clamped to the preedit length.
 */
void inputMethodHandlePreedit(const char *text, int caret);
Bool inputMethodQueuedCommitEndsPreedit(XIM method);
void inputMethodDiscardQueuedPreedit(void);
const char *inputMethodPendingText(unsigned long commitId);
const char *inputMethodPendingTextForIC(unsigned long commitId, XIC ic);
void inputMethodConsumePendingText(unsigned long commitId);
KeySym getKeySymForChar(char c);

#endif /* INPUTMETHOD_H */
