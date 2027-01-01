/**
 * lxmf_lcd.cpp — on-device "LXMessenger" launcher program (LVGL).
 *
 * Models the web UI LXMF messenger across three screens within the one program
 * layer (mirroring the Settings program's page model):
 *   - Identity picker: shown first only when more than one identity is usable
 *     (up + announcing). A tap selects the slot and the program continues into
 *     the list — the web spawns one Messages window per identity; on a single
 *     launcher tile we pick up front instead. One usable identity skips it;
 *     none falls through to the list's "create an identity" guidance.
 *   - List: two tabs, each with its own search box on top (focused on entry
 *     where the device has keys, so typing goes straight into it; where it has
 *     none the box is left alone and a tap on it raises the on-screen
 *     keyboard). Contacts is selected first.
 *       Contacts:    peers you've messaged, newest-comms first; name +
 *                     last-message preview, a last-heard-announce age badge at
 *                     the right, and a circled-i button opening the contact
 *                     info page (which holds the delete flow). A
 *                     bare 32-hex query offers "message this address".
 *       On the Mesh:  every dest heard announcing within s.lxmf.on_mesh_expire
 *                     seconds (default 3600; 0 = all), newest first, age-badged.
 *                     No dedup with Contacts. The announce catalogue can hold
 *                     thousands, so it's capped (MESH_ROW_CAP) with a footer
 *                     noting the remainder; the search box narrows it.
 *   - Thread:   a top bar (back chevron + peer name; tapping anywhere else on
 *     it opens the contact info page; a scroll-to-bottom chevron at the right
 *     appears only while the view isn't already at the bottom), the message
 *     bubbles (in left / out right), and a compose row (textarea + Send) at
 *     the end of the chat. The compose field is focused when the thread opens
 *     on a device with keys; on one without, a tap on it raises the on-screen
 *     keyboard, which types into that same field — so the expand pill and the
 *     Send button mean what they mean everywhere. The thread runs fullscreen (no
 *     system status bar).
 *   - Contact info: peer name + the destination hash grouped in fours + a
 *     last-heard line + a Delete button: a choice of what to delete
 *     (conversation and contact, messages only, messages older than an age),
 *     then a confirm naming it. Opened from a contact row's circled-i or the
 *     thread top bar; its back chevron returns to whichever screen opened it.
 *
 * Layout is tuned for density: 1px vertical padding throughout, a smaller font,
 * single-line conversation summaries. Message/preview/name text is run through
 * printable() — control bytes and any codepoint the font can't draw are dropped,
 * so unrenderable unicode never leaves placeholder boxes (printable codepoints
 * the font does carry, e.g. accented Latin, pass through unchanged).
 *
 * Storage is the API (same keys the browser uses):
 *   s.lxmf.id.<n>.msgs.<peer>.<key>.{dir,content,ts,read,stage}   messages
 *   s.lxmf.id.<n>.contacts.<peer>.display_name                    names
 *   lxmf.id.<n>.up / .dest_hash / .identity_hash                  identity live
 *   lxmf.announces.<hex>.{last,hops,cost,ratchet,name}            heard peers
 *   lxmf.id.<n>.cmd.send = "<peer>/<key>"                         send sentinel
 * Everything runs on the lcd task; storage subscriptions are dispatched there,
 * so we touch LVGL straight from the change callback.
 */
#include "lcd.h"
#include "lcd_app.h"   /* LcdApp + lcdInstall */
#include "lcd_input_box.h"   /* generic auto-grow text entry + caret behaviours */
#include "lxmf_app.h"  /* LxmfApp — this straddle's services: class */
#include "lxmf.h"      /* LxmfStatus / lxmfStatusName — shared message-status enum */
#include "mem.h"
#include "storage.h"
#include "compat.h"
#include "esp_timer.h"

#include <string>
#include <string_view>
#include <vector>
#include <set>
#include <unordered_map>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>

namespace {

/* ---- look & feel (dense) ---- */

/* The vector UI face at the platform zoom (was the montserrat_12 bitmap). Set by
 * refreshFont() at the top of each top-level build, before any label or the
 * printable() coverage check reads it. All UI + its storage callbacks run on the
 * lcd task, so the (non-thread-safe) vector glyph lookups are safe. The bitmap
 * default only covers the pre-build window. */
const lv_font_t* kFont = &lv_font_montserrat_12_latin;
const lv_font_t* kFontSmall = &lv_font_montserrat_12_latin;   /* meta time / date pills */
const lv_font_t* kFontTiny  = &lv_font_montserrat_12_latin;   /* status name (a touch smaller) */
void refreshFont() {
    kFont      = lcdFont(LcdFace::UI, lcdPx(14));
    kFontSmall = lcdFont(LcdFace::UI, lcdPx(11));
    kFontTiny  = lcdFont(LcdFace::UI, lcdPx(9));
}

const int HDR_H = 30;   /* thread top bar height — tall: the bar itself is the tap
                           target that opens the contact info page */

/* On-the-mesh render cap: heard announces can number in the thousands
 * (s.lxmf.max_announces defaults to 2048 with 8 MB of PSRAM). One LVGL row per peer would blow the
 * heap and stall the list, so we sort by recency and draw at most this many; a
 * footer notes the remainder, and the search box narrows the column. */
const int MESH_ROW_CAP = 48;

/* Debounce the search: rebuildList walks the message store + the (up to
 * thousands) announce catalogue and re-creates every row, which runs on the lcd
 * task at a higher prio than the core-1 keyboard poll. Doing it inline on every
 * keystroke stalls that poll long enough that the C3 keyboard (which holds only
 * the last unread key, no real FIFO) overwrites keys typed during the rebuild —
 * they go missing. So coalesce: rebuild once the typing pauses this long. */
const int SEARCH_DEBOUNCE_MS = 300;

/* Thread pagination. A long conversation renders only a window of bubbles: the
 * newest PAGE_SIZE on open, extended by "load earlier"/"newer". PAGE_MIN is the
 * runt-guard — a "newer" gap this small snaps straight to the full newest page
 * instead of minting a sliver. MAXSPAN bounds the window once you page back into
 * history (while pinned to newest it grows freely, keeping the reconcile append-
 * only for live messages). */
const size_t PAGE_SIZE = 40, PAGE_MIN = 12, MAXSPAN = 80;

/* Resident scroll-list top pad. scrollThreadBottom grows it past this to absorb
 * slack so the compose entry's bottom always meets the screen bottom (see there). */
const int THREAD_PAD_TOP = 1;

/* On-the-Mesh live-refresh throttle. While that column is the visible tab it's
 * fed by the announce firehose (several writes a second on a busy mesh). Even
 * coalesced, rebuilding the sorted catalogue that often burns the lcd task and
 * fights the reader, so: rebuild at most once per MESH_MIN_REBUILD_MS, and hold
 * off entirely until the list has been still (no user scroll) for
 * MESH_SCROLL_QUIET_MS — never re-render under a moving finger. */
const uint32_t MESH_MIN_REBUILD_MS  = 2000;
const uint32_t MESH_SCROLL_QUIET_MS = 5000;

/* Keep only what the UI font can actually draw: strip C0/C1 control bytes and any
 * codepoint with no glyph (emoji, CJK, …). Valid UTF-8 multibyte sequences whose
 * glyph the font carries (accented Latin, if present) pass through unchanged.
 * `oneLine` folds CR/LF/TAB to a single space (previews); else newlines stay. */
std::string printable(std::string_view in, bool oneLine) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0, n = in.size();
    while (i < n) {
        uint8_t b = (uint8_t)in[i];
        uint32_t cp; size_t len;
        if      (b < 0x80)          { cp = b;        len = 1; }
        else if ((b & 0xE0) == 0xC0){ cp = b & 0x1F; len = 2; }
        else if ((b & 0xF0) == 0xE0){ cp = b & 0x0F; len = 3; }
        else if ((b & 0xF8) == 0xF0){ cp = b & 0x07; len = 4; }
        else { i++; continue; }                       /* stray continuation / invalid lead */
        if (i + len > n) break;                        /* truncated tail */
        bool ok = true;
        for (size_t k = 1; k < len; k++) {
            uint8_t c = (uint8_t)in[i + k];
            if ((c & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (c & 0x3F);
        }
        if (!ok) { i++; continue; }
        size_t at = i;
        i += len;

        if (cp == '\n' || cp == '\r' || cp == '\t') { out += oneLine ? ' ' : (char)cp; continue; }
        if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) continue;   /* C0 / DEL / C1 */
        lv_font_glyph_dsc_t g;
        if (!lv_font_get_glyph_dsc(kFont, &g, cp, 0) || g.is_placeholder) continue;
        out.append(in.data() + at, len);
    }
    return out;
}

lv_obj_t* mkLabel(lv_obj_t* parent, const std::string& txt, lv_color_t color) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, kFont, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, txt.c_str());
    return l;
}

/* ---- model (lcd-task-only, no locks) ---- */

struct Msg {
    std::string peer, key, content;
    std::string message_id;   /* SHA-256 hex64 */
    std::string reply_to;     /* message_id this one replies to, empty = not a reply */
    /* The fragment of that message the sender picked out (FIELD_REPLY_QUOTE).
     * Empty on a reply to the message as a whole, where the quote line is taken
     * from our own copy of it. Drawn only where it really occurs there. */
    std::string reply_quote;
    uint8_t status = 0;    /* LxmfStatus code */
    uint8_t tries  = 0;    /* try count; 255 = gave up (terminal) */
    long ts = 0;           /* sender's clock (display) */
    long recv_ts = 0;      /* monotonic receive time (date-separator anchor) */
    bool in = false;
    /* A proxy server withheld this body: the bubble offers the download rather
     * than the text. Empty content is a legitimate message, so this is a field
     * on the record and never inferred. */
    bool body_absent = false;
    long body_size = 0;
    /* A group's copy of a member's message: who wrote it (32-hex) and the
     * first 3 bytes of the message_id of their original. All-zero / empty = not
     * a group copy. */
    std::string group_from;
    std::string orig_id;
    /* A notice from the group itself: what happened (1 added, 2 removed, 3 left,
     * 4 deleted; 0 = not a notice) and whom it happened to (comma-separated
     * 32-hex). */
    uint8_t group_event = 0;
    std::string group_subjects;
    bool command = false;     /* a command this device sent a group — never drawn */
    uint32_t self_destruct = 0;   /* seconds after opening it disappears; 0 = never */
    uint8_t  sd_note = 0;         /* LXMF_SD_NOTE_* */
    long     opened_ts = 0;       /* unix s first shown; 0 = not yet */
};

struct Ann { std::string hash, name; long last = 0; };   /* a heard announce */

int               g_id = -1;            /* active identity index, -1 = none/unpicked */
std::string       g_msgsPrefix;         /* "s.lxmf.id.N.msgs" */
std::vector<Msg>  g_msgs;               /* non-draft messages for the open conversation */

/* One entry per rendered bubble, in render order, so a live change reconciles
 * against the existing widgets instead of clearing + rebuilding the whole
 * thread: a stage transition updates one glyph, a new message appends one
 * bubble, and only a structural change (delete/reorder) falls back to a full
 * rebuild. `meta` is the bubble's meta row (timestamp + delivery glyph). */
struct BubbleRef {
    std::string mid; uint8_t status; uint8_t tries; lv_obj_t* meta;
    int sdStep = 0;             /* the timer face drawn; 0 = no timer */
    bool sdWarn = false;        /* "does not support disappearing messages" above it */
};
std::vector<BubbleRef> g_bubbles;
std::vector<Ann>  g_anns;               /* heard announces (on-the-mesh column) */
std::unordered_map<std::string, size_t> g_annIx;   /* hash -> index in g_anns (O(1) name/last lookup) */
/* ---- list rows: reconcile model (tag + patch instead of clear + rebuild) ----
 * Each visible row of a tab list is tracked by a stable KEY (the peer hash for a
 * conversation / mesh row; a "\x01…" sentinel for the New/footer/empty decoration
 * rows) plus a SIGNATURE of everything it renders EXCEPT the age badge. A refresh
 * builds the target row set as specs, then reconciles against the live widgets:
 * an unchanged key+sig is reused untouched, a changed sig recreates that one row,
 * a new key builds one row, a vanished key deletes one, and a final move pass
 * reorders in place. Age is deliberately out of the sig, so time passing alone
 * never churns a row — a badge re-ages only when its row is next legitimately
 * rebuilt (ages were always event-driven, never a ticking clock). This mirrors
 * the thread's bubble reconcile (g_bubbles). */
enum RowKind { RK_CONTACT, RK_PEER, RK_GROUP, RK_EMPTY };
struct RowSpec {
    RowKind     kind = RK_EMPTY;
    std::string key, sig;               /* reconcile identity + change detector */
    std::string peer, title, sub, age;
    lv_color_t  titleColor{};
    int         unread = 0;
    bool        group = false;          /* the peer is a group: the row carries its icon */
};
struct ListRow { std::string key, sig; lv_obj_t* obj = nullptr; };   /* one live row */
std::vector<ListRow> g_rowsC;           /* Contacts rows in render order (search box excluded) */
std::vector<ListRow> g_rowsM;           /* On-the-Mesh rows in render order */
bool g_annsLoaded = false;              /* g_anns walked at least once (gate the O(N) reload) */

/* A large populate (fresh open / identity switch / cleared search) is spread over
 * several LCD-loop turns: build LIST_CHUNK rows, let the loop render + drain input,
 * repeat. Off-screen rows draw for free, so this only ever adds responsiveness. */
const int LIST_CHUNK = 8;
struct ChunkJob {
    lv_obj_t*             list;
    std::vector<ListRow>* model;
    std::vector<RowSpec>  target;       /* 1:1 with *model; pending slots have obj == null */
    bool                  keepScroll;
    int32_t               scrollY;
    lv_timer_t*           timer;
    ChunkJob**            slot;         /* &g_chunkC / &g_chunkM — nulled on finish */
};
ChunkJob* g_chunkC = nullptr;
ChunkJob* g_chunkM = nullptr;
/* A tappable link in the open thread: the shared sentinel a tap writes, and
 * its value before the "|<nonce>". */
struct LinkTarget { const char* key; std::string value; };
std::vector<LinkTarget> g_linkTargets;  /* per tappable message link in the open thread */
std::string       g_curPeer;            /* peer of the open thread */
std::string       g_pendingOpenPeer;    /* contact tapped in nomad, awaiting an identity pick */
std::string       g_qContacts;          /* Contacts-tab search-box text */
std::string       g_qMesh;              /* On-the-Mesh-tab search-box text */
int               g_activeTab = 0;      /* 0 = Contacts, 1 = On the Mesh (default Contacts) */
bool              g_subscribed = false;
bool              g_refreshPending = false;   /* a coalesced view rebuild is queued */
bool              g_refreshMsgs    = false;   /* pending changes dirtied the msgs walk */
bool              g_refreshAnns    = false;   /* pending changes dirtied the announce walk */
bool              g_listDirty      = false;   /* list rows need a rebuild: a contacts/msg change always
                                                 sets it; an announce-only change sets it only while the
                                                 mesh column is the visible tab (else it's deferred to the
                                                 tab switch — see onStorageChange/setActiveTab). Survives
                                                 thread-view refreshes, so returning from a conversation
                                                 with no change never rebuilds */
int               g_listBuiltId    = -2;      /* identity the visible list was last built for (-2 = never).
                                                 A fresh open / identity switch differs → forces one build;
                                                 a plain return from a conversation matches → no rebuild */
lv_timer_t*       g_searchTimer = nullptr;        /* one-shot search debounce (null = idle) */
uint32_t          g_lastMeshBuild  = 0;   /* millis() of the last rebuild while the mesh column was visible */
uint32_t          g_lastMeshScroll = 0;   /* millis() of the last USER scroll on the mesh list (throttle gate) */

lv_obj_t* s_layer    = nullptr;
lv_obj_t* s_idpick   = nullptr;         /* identity picker (first screen, >1 ident) */
lv_obj_t* s_contacts = nullptr;         /* list screen: tab bar + two tab pages */
lv_obj_t* s_tabBtnC  = nullptr;         /* "Contacts" tab button */
lv_obj_t* s_tabBtnM  = nullptr;         /* "On the Mesh" tab button */
lv_obj_t* s_pnBtn    = nullptr;         /* envelope button right of the tabs: check the
                                           propagation nodes now (hidden with none set) */
lv_obj_t* s_grpBtn   = nullptr;         /* new-group button, left of the envelope (an
                                           account must be open) */
lv_obj_t* s_grpBtnImg = nullptr;        /* its group glyph */
lv_timer_t* g_grpIconTimer = nullptr;   /* re-applies the glyph until its raster lands */
lv_obj_t* s_grpPage  = nullptr;         /* create-group / add-members page (rebuilt per open) */
lv_obj_t* s_pnToast   = nullptr;        /* its buttonless acknowledgement, self-closing */
lv_timer_t* s_pnToastTimer = nullptr;
lv_obj_t* s_tabContacts = nullptr;      /* Contacts page (search + list); shown when tab 0 */
lv_obj_t* s_tabMesh  = nullptr;         /* On-the-Mesh page (search + list); shown when tab 1 */
lv_obj_t* s_searchC  = nullptr;         /* search textarea atop the Contacts list */
lv_obj_t* s_searchM  = nullptr;         /* search textarea atop the On-the-Mesh list */
lv_obj_t* s_listC    = nullptr;         /* Contacts row container (cleaned+rebuilt) */
lv_obj_t* s_listM    = nullptr;         /* On-the-Mesh row container (cleaned+rebuilt) */
lv_obj_t* s_thread   = nullptr;         /* conversation screen (built once, reused) */
lv_obj_t* s_msgList  = nullptr;         /* scroll container inside s_thread */
lv_obj_t* s_bubbles  = nullptr;         /* bubble column (cleaned+rebuilt) inside s_msgList */
lv_obj_t* s_earlierBtn = nullptr;       /* "load earlier messages" (top of the scroll area) */
lv_obj_t* s_newerBtn = nullptr;         /* "▼ N newer messages" (bottom of the scroll area) */
lv_obj_t* s_newerLbl = nullptr;         /* label inside s_newerBtn — count is live-updated */
lv_obj_t* s_loading  = nullptr;         /* "<loading conversation>" placeholder (floating, centered) */
/* History overlay — a second scroll page stacked over the resident one (which
 * stays built, always at the newest messages). "Load earlier" opens it; it pages
 * back independently and holds no composer. Closing just hides it, so returning to
 * the newest is instant with no re-render. */
lv_obj_t* s_histWrap    = nullptr;      /* grow-sibling of s_msgList; shown ⇒ resident hidden */
lv_obj_t* s_histList    = nullptr;      /* its scroll container */
lv_obj_t* s_histBubbles = nullptr;      /* its bubble column (clean+rebuilt each page) */
lv_obj_t* s_histEarlier = nullptr;      /* overlay "load earlier" */
lv_obj_t* s_histNewer   = nullptr;      /* overlay "load newer" (toward the resident boundary) */
lv_obj_t* s_histNewerLbl = nullptr;
std::vector<std::pair<lv_obj_t*, long>> g_histDateSeps;
size_t    h_winLo = 0, h_winHi = 0;     /* overlay window into the curPeer slice */
/* Rendered window over the open conversation's message list (indices into the
 * curPeer slice of g_msgs). The resident page is pinned to newest (g_atNewest
 * stays true); older messages are browsed in the history overlay. */
size_t    g_winLo = 0, g_winHi = 0;
bool      g_atNewest = true;
lv_timer_t* g_threadLoadTimer = nullptr;   /* defers the heavy load/render so the shell paints first */
bool      g_needMsgLoad = false;           /* the pending render must refreshMsgs() first (a fresh open) */
int       g_scrollAfter = 0;               /* 0 = to bottom, 1 = keep g_anchorMid in view */
std::string g_anchorMid;                   /* bubble to hold steady across a paging rebuild */
/* Where each conversation was left: the record key of the message at the top of
 * the viewport, absent for "at the newest". Reopening a conversation lands there
 * instead of at its newest message.
 *
 * A key, not a scroll offset: the thread is rebuilt from the store on every open
 * and anything that arrived meanwhile moves every offset, while the message the
 * reader had at the top is still that message. Keyed by peer alone — an identity
 * switch clears it, and a fresh app layer starts empty, so it never outlives the
 * session or reaches storage. */
std::unordered_map<std::string, std::string> g_leftAt;
std::vector<BubbleRef> g_histRefs;         /* the overlay's rendered bubbles, in render order */
std::string g_histAnchor;                  /* record key the next overlay render lands on ("" = its bottom) */
/* Inline day separators (recv_ts-anchored) + the floating sticky date that shows
 * the current day while scrolling and fades after a pause. */
std::vector<std::pair<lv_obj_t*, long>> g_dateSeps;   /* separator widget + its recv_ts */
lv_obj_t* s_stickyDate = nullptr;          /* floating date pill below the header */
lv_obj_t* s_stickyLbl  = nullptr;
lv_timer_t* g_stickyFadeTimer = nullptr;   /* fades the sticky 2 s after the last scroll */
lv_obj_t* s_sdWarn    = nullptr;           /* floating "does not support disappearing messages" */
lv_obj_t* s_sdWarnLbl = nullptr;
lv_timer_t* g_sdTimer = nullptr;           /* 1 s: timer faces move on, and expiry */
lv_obj_t* s_threadName = nullptr;       /* header peer-name label */
lv_obj_t* s_threadDown = nullptr;       /* header scroll-to-bottom chevron (hidden at bottom) */
lv_obj_t* s_threadLink = nullptr;       /* header link indicator/toggle image (chain=up, broken-chain=down) */
lv_obj_t* s_threadSig  = nullptr;       /* header signal bars (contact rssi/snr, falling back to gw) */
lv_obj_t* s_gwBars     = nullptr;       /* system status-bar signal bars (rnsd.gw.*), created once */
lv_obj_t* s_proxyInd   = nullptr;       /* system status-bar proxy arrow (lxmf.id.<n>.proxy_link), created once */
lv_obj_t* s_info     = nullptr;         /* contact info page (covers list or thread; rebuilt per open) */
lv_obj_t* s_msgDetail = nullptr;        /* per-message detail page (covers the thread; rebuilt per open) */
lv_obj_t* s_confirm  = nullptr;         /* delete choice / confirm overlay (child of s_info) */
lv_obj_t* s_pingLbl  = nullptr;         /* Ping result, under the info page's button row (child of s_info) */
std::string g_infoPeer;                 /* peer shown on the contact info page */
bool      g_infoFromThread = false;     /* where its back chevron returns to */
lv_obj_t* s_compose  = nullptr;         /* compose entry (lcdInputBox) */
lv_obj_t* s_comp     = nullptr;         /* the compose row — last item in the scroll stream */
lv_obj_t* s_rc       = nullptr;         /* controls stacked at the entry's right (pill + Send) */
lv_obj_t* s_send     = nullptr;         /* Send button — shown only once the composer is expanded */
lv_obj_t* s_sendIcon = nullptr;         /* the Send button's paper-plane image (white on blue) */
lv_obj_t* s_composePill  = nullptr;     /* expand pill (↑), left of the entry — shown collapsed */
lv_obj_t* s_collapsePill = nullptr;     /* collapse pill (↓), right by Send — shown expanded */
bool      g_composeExpanded  = false;   /* fixed 8-line composer (vs the 1–4 line quick field) */
/* The reply the composer is holding: the record key of the message being
 * answered, its message_id (which is what goes on the wire), and the fragment of
 * it the user selected ("" = the message as a whole, quoted from each end's own
 * copy). Cleared by the send it rides on, by the strip's (x), and by leaving the
 * conversation. */
std::string g_replyKey, g_replyMid, g_replyQuote;
lv_obj_t* s_replyBar = nullptr;         /* that reply's quote strip, above the entry */
lv_obj_t* s_replyWho = nullptr;         /* "Replying to <name>" */
lv_obj_t* s_replyLbl = nullptr;         /* the quoted line */

void refreshMsgs();
void refreshAnnounces();
void rebuildList(bool keepScroll = false);
void rebuildThread();
void showMsgDetail(const std::string& mkey);
void bindMsgDetail(lv_obj_t* o, const std::string& key);
void threadSnapNewest();
void applyComposeMode();
void scrollThreadBottom(bool anim);
void openHistory();
void openHistoryAt(size_t ix, const std::string& mid);
void rememberThreadPos();
void closeHistory();
void renderHistory();
void updateHistButtons(size_t total);
void updatePageButtons(size_t total);
void showLoading(bool on);
void beginThreadLoad();
void updateStickyDate();
void updateSdWarn();
void showContacts();
void setActiveTab(int n, bool keepScroll = false);
void openThread(const std::string& peer);
void scheduleRefresh();
void scheduleRefreshIn(uint32_t ms);
void updateThreadSignal();
lv_obj_t* makeSignalBars(lv_obj_t* parent);
void setSignalBars(lv_obj_t* box, int local, int remote = -1, int heightPct = 100);
int signalBarsAt(const std::string& prefix);
std::string peerMeasBase(const std::string& peer);
int peerSignalBars(const std::string& peer);
lv_obj_t* makeProxyArrow(lv_obj_t* parent, lv_color_t color);
void tintProxyArrow(lv_obj_t* box, lv_color_t c);
void proxyStatusUpdate(const char* = nullptr, const char* = nullptr);
void bindPeer(lv_obj_t* o, lv_event_cb_t cb, const std::string& peer);
void maybeOpenPending();
void onLcdOpenUrl(const char* key, const char* val);
void showInfo(const std::string& peer);
void closeInfo();
void closeGroupPage();
void reflectGroupButton();
const char* groupEndedLine(const std::string& peer);
void updateThreadDownVis();
void updateThreadLink();
lv_obj_t* confirmButton(lv_obj_t* parent, const char* text, lv_color_t bg);
void applyReplyBar();
void cancelReply();
void dismissMsgActions();
void clearSelection();

/* ---- deferred focus ----
 * The launcher tile (or a tapped row) is focused into the input group on
 * click-release — AFTER our open handlers run — so an immediate focus is stolen
 * back. Fire it from a one-shot timer once that settles (mirrors cliFocus). */
lv_obj_t* g_focusTarget = nullptr;
void focusTimerCb(lv_timer_t*) {
    if (g_focusTarget && lv_obj_is_valid(g_focusTarget) && lcdInputGroup())
        lv_group_focus_obj(g_focusTarget);
}

/* Resting focus on a TEXT field means "start typing" — worth having where there
 * are keys, worth nothing where the answer is a tap. On a device typing off the
 * panel the field is left unfocused: a caret that cannot be written into reads
 * as a screen that is waiting for something, and putting the keyboard up unasked
 * would take half the conversation the operator just opened.
 * Buttons keep their focus on every device; this is about fields alone. */
bool focusWorthPlacing(lv_obj_t* o) {
    return !(lcdKeyboardOnScreen() && lv_obj_check_type(o, &lv_textarea_class));
}

void deferFocus(lv_obj_t* o) {
    if (!o || !focusWorthPlacing(o)) return;
    g_focusTarget = o;
    lv_timer_t* ft = lv_timer_create(focusTimerCb, 40, nullptr);
    lv_timer_set_repeat_count(ft, 1);
}

/* Deferred focus that pins a scroll position. The search box is child 0 of the
 * scrollable list, so focusing it drags the list to the top — unwanted when
 * returning from a conversation (the list should stay exactly where it was).
 * Capture the scroll now and restore it right after the deferred focus lands. */
lv_obj_t* g_pinList = nullptr;
int32_t   g_pinScrollY = 0;
void pinFocusCb(lv_timer_t*) {
    if (g_focusTarget && lv_obj_is_valid(g_focusTarget) && lcdInputGroup())
        lv_group_focus_obj(g_focusTarget);
    if (g_pinList && lv_obj_is_valid(g_pinList))
        lv_obj_scroll_to_y(g_pinList, g_pinScrollY, LV_ANIM_OFF);
}
void deferFocusPinScroll(lv_obj_t* o, lv_obj_t* list) {
    if (!o || !focusWorthPlacing(o)) return;
    g_focusTarget = o;
    g_pinList     = list;
    g_pinScrollY  = list ? lv_obj_get_scroll_y(list) : 0;
    lv_timer_t* ft = lv_timer_create(pinFocusCb, 40, nullptr);
    lv_timer_set_repeat_count(ft, 1);
}

/* ---- small text helpers ---- */

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(' ');
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(' ');
    return s.substr(a, b - a + 1);
}
/* Typed hex may be grouped with spaces ("1303 a636 ..."); drop all whitespace. */
std::string nospace(const std::string& s) {
    std::string o;
    for (char c : s) if (!isspace((unsigned char)c)) o += c;
    return o;
}
bool isHex32(const std::string& s) {
    if (s.size() != 32) return false;
    for (char c : s) if (!isxdigit((unsigned char)c)) return false;
    return true;
}
/* A typed address: whitespace dropped, and a full 64-hex hash cut to the
 * leading 32 hex that address a destination. */
std::string hexAddr(const std::string& s) {
    std::string h = nospace(s);
    if (h.size() == 64 && isHex32(h.substr(0, 32)) && isHex32(h.substr(32))) h.resize(32);
    return h;
}
/* needle is already lowercased + trimmed; hash is lowercase hex and is matched
 * against the needle as a typed address (see hexAddr). */
bool qmatch(const std::string& needle, const std::string& name, const std::string& hash) {
    if (needle.empty()) return true;
    return lower(name).find(needle) != std::string::npos ||
           hash.find(hexAddr(needle)) != std::string::npos;
}

/* ---- identity ---- */

/* A group (`s.lxmf.id.<n>.kind = group`) occupies an identity slot but is not an
 * account: it is never listed, picked or opened as one. Its owner reaches it as
 * a contact. */
bool isGroupSlot(int n) {
    char k[40];
    snprintf(k, sizeof k, "s.lxmf.id.%d.kind", n);
    return storageGetStr(k, "") == "group";
}

/* The group slot on this device whose address is `peer` and which the open
 * account owns, or -1. Only the owner administers a group's members. */
int ownedGroupSlot(const std::string& peer) {
    if (g_id < 0 || peer.empty()) return -1;
    for (int n = 0; n < LXMF_MAX_IDENTITIES; n++) {
        if (!isGroupSlot(n)) continue;
        char k[48];
        snprintf(k, sizeof k, "lxmf.id.%d.dest_hash", n);
        if (storageGetStr(k, "") != peer) continue;
        snprintf(k, sizeof k, "s.lxmf.id.%d.group_owner", n);
        if (storageGetInt(k, -1) == g_id) return n;
    }
    return -1;
}

/* The open account's contact `peer` is a group (`contacts.<peer>.group`). */
bool peerIsGroup(const std::string& peer) {
    if (g_id < 0 || peer.empty()) return false;
    char k[96];
    snprintf(k, sizeof k, "s.lxmf.id.%d.contacts.%s.group", g_id, peer.c_str());
    return storageGetInt(k, 0) != 0;
}

/* Where the open account stands with group `peer` (`contacts.<peer>.group_state`):
 * 0 member, 1 leaving (asked, not yet answered), 2 left, 3 removed, 4 deleted. */
enum { GS_MEMBER = 0, GS_LEAVING = 1, GS_LEFT = 2, GS_REMOVED = 3, GS_DELETED = 4 };
int groupState(const std::string& peer) {
    if (g_id < 0 || peer.empty()) return GS_MEMBER;
    char k[104];
    snprintf(k, sizeof k, "s.lxmf.id.%d.contacts.%s.group_state", g_id, peer.c_str());
    return storageGetInt(k, GS_MEMBER);
}

/* Loaded = the firmware has published this slot's delivery address. That happens
 * from local crypto at boot, before the mailbox connects — so a loaded
 * identity's stored history is viewable straight away, and only sending waits
 * for `up`. A config-only slot (no private key) never gets a dest_hash, so it's
 * excluded — which is exactly right, it can never come up. */
void loadedIds(std::vector<int>& out) {
    out.clear();
    for (int n = 0; n < LXMF_MAX_IDENTITIES; n++) {
        if (isGroupSlot(n)) continue;
        char k[40];
        snprintf(k, sizeof k, "lxmf.id.%d.dest_hash", n);
        if (!storageGetStr(k, "").empty()) out.push_back(n);
    }
}

/* Ready = the firmware says this slot can take a message: its delivery dest is
 * connected, or the account is proxied and sends go to the server over the
 * Channel. Sending is gated on this even once history is already shown. Not
 * `up`, which a proxied slot never is — it registers nothing here, and gating
 * on it strands a working account behind the composer's waiting message. */
bool idReady(int n) {
    if (n < 0) return false;
    char k[40];
    snprintf(k, sizeof k, "lxmf.id.%d.ready", n);
    return storageGetInt(k, 0) == 1;
}

/* Persistent slots that exist in config (the label survives reboot), split by
 * whether they're enabled. Available from storage the instant we open, long
 * before the firmware brings a mailbox up. A configured-but-not-yet-up slot is
 * the normal post-reset state while rnsd + the mailbox come up — distinct from
 * "no identity at all", so the empty-list guidance can say the right thing
 * instead of falsely telling the user to create one. */
void configuredIds(std::vector<int>& enabled, std::vector<int>& disabled) {
    enabled.clear(); disabled.clear();
    for (int n = 0; n < LXMF_MAX_IDENTITIES; n++) {
        if (isGroupSlot(n)) continue;
        char k[48];
        snprintf(k, sizeof k, "s.lxmf.id.%d.label", n);
        if (!storageExists(k)) continue;
        snprintf(k, sizeof k, "s.lxmf.id.%d.enabled", n);
        (storageGetInt(k, 1) != 0 ? enabled : disabled).push_back(n);
    }
}

std::string idLabel(int n) {
    char k[48];
    snprintf(k, sizeof k, "s.lxmf.id.%d.display_name", n);
    std::string s = storageGetStr(k, "");
    if (s.empty()) { snprintf(k, sizeof k, "s.lxmf.id.%d.label", n); s = storageGetStr(k, ""); }
    if (s.empty()) s = "identity " + std::to_string(n);
    return printable(s, true);
}

void selectId(int n) {
    if (n != g_id) g_leftAt.clear();   /* another identity's conversations, keyed by the same peers */
    g_id = n;
    g_msgsPrefix = (n >= 0) ? ("s.lxmf.id." + std::to_string(n) + ".msgs") : "";
    refreshMsgs();
    proxyStatusUpdate();  /* the status-bar proxy arrow follows the selected slot */
    reflectGroupButton();
}

std::string peerName(const std::string& peer) {
    char k[96];
    snprintf(k, sizeof k, "s.lxmf.id.%d.contacts.%s.display_name", g_id, peer.c_str());
    std::string n = storageGetStr(k, "");
    if (!n.empty()) return printable(n, true);
    /* No stored contact name — fall back to the name we last heard this dest
     * announce (already parsed into g_anns for the on-the-mesh column). Covers
     * contacts stubbed hash-only before an announce arrived, and any left over
     * from before the send path learned to seed the name. */
    auto it = g_annIx.find(peer);
    if (it != g_annIx.end() && !g_anns[it->second].name.empty())
        return g_anns[it->second].name;
    return peer.substr(0, 8) + "...";
}

/* ---- message store: rebuilt from storage via a leaf walk ---- */

void msgCb(const char* key, const char* val) {
    /* key = "s.lxmf.id.N.msgs.<peer>.<mkey>.<field>" */
    size_t plen = g_msgsPrefix.size();
    if (strncmp(key, g_msgsPrefix.c_str(), plen) != 0) return;
    const char* rest = key + plen;
    if (*rest == '.') rest++;
    const char* d1 = strchr(rest, '.'); if (!d1) return;
    std::string peer(rest, d1 - rest);
    const char* mk = d1 + 1;
    const char* d2 = strchr(mk, '.'); if (!d2) return;
    std::string mkey(mk, d2 - mk);
    const char* field = d2 + 1;
    if (strchr(field, '.')) return;     /* deeper than a leaf field */

    Msg* m = nullptr;
    for (auto& x : g_msgs) if (x.peer == peer && x.key == mkey) { m = &x; break; }
    if (!m) { g_msgs.emplace_back(); m = &g_msgs.back(); m->peer = peer; m->key = mkey; }

    if      (!strcmp(field, "dir"))     m->in     = (val && !strcmp(val, "in"));
    else if (!strcmp(field, "content")) m->content = val ? val : "";
    else if (!strcmp(field, "ts"))      m->ts     = val ? atol(val) : 0;
    else if (!strcmp(field, "recv_ts")) m->recv_ts = val ? atol(val) : 0;
    else if (!strcmp(field, "status"))  m->status = val ? (uint8_t)atoi(val) : 0;
    else if (!strcmp(field, "tries"))   m->tries  = val ? (uint8_t)atoi(val) : 0;
    else if (!strcmp(field, "message_id")) m->message_id = val ? val : "";
    else if (!strcmp(field, "reply_to"))    m->reply_to    = val ? val : "";
    else if (!strcmp(field, "reply_quote")) m->reply_quote = val ? val : "";
    else if (!strcmp(field, "body_absent")) m->body_absent = val && atoi(val) != 0;
    else if (!strcmp(field, "body_size"))   m->body_size   = val ? atol(val) : 0;
    else if (!strcmp(field, "group_from"))  m->group_from  = val ? val : "";
    else if (!strcmp(field, "orig_id"))     m->orig_id     = val ? val : "";
    else if (!strcmp(field, "group_event")) m->group_event = val ? (uint8_t)atoi(val) : 0;
    else if (!strcmp(field, "group_subjects")) m->group_subjects = val ? val : "";
    else if (!strcmp(field, "command"))     m->command = val && atoi(val) != 0;
    else if (!strcmp(field, "self_destruct")) m->self_destruct = val ? (uint32_t)atol(val) : 0;
    else if (!strcmp(field, "sd_note"))     m->sd_note = val ? (uint8_t)atoi(val) : 0;
    else if (!strcmp(field, "opened_ts"))   m->opened_ts = val ? atol(val) : 0;
}

/* The empty message that set the conversation's timer: a centred line. */
bool isSdNotice(const Msg& m) {
    return m.sd_note == LXMF_SD_NOTE_SET && m.content.empty() && !m.body_absent;
}

/* A message on a timer — the notice that set one is not. */
bool sdTimed(const Msg& m) { return m.self_destruct > 0 && !isSdNotice(m); }

bool sdTimeValid() { return storageGetInt("sys.time.valid", 0) != 0; }

/* Past its time: opened, and self_destruct seconds gone since. */
bool sdExpired(const Msg& m, long now) {
    return sdTimed(m) && m.opened_ts > 0 && now >= m.opened_ts + (long)m.self_destruct;
}

/* Which of the 12 timer faces: how much of it is left, in twelfths, 1..12. */
int sdStep(uint32_t sd, long opened, long now) {
    if (opened <= 0 || sd == 0) return 12;
    long left = opened + (long)sd - now;
    if (left <= 0) return 1;
    int s = (int)((left * 12 + sd - 1) / sd);
    return s < 1 ? 1 : s > 12 ? 12 : s;
}

const char* sdIconName(int step) {
    static const char* const kNames[] = {
        "timer-1", "timer-2", "timer-3", "timer-4",  "timer-5",  "timer-6",
        "timer-7", "timer-8", "timer-9", "timer-10", "timer-11", "timer-12",
    };
    return kNames[(step < 1 ? 1 : step > 12 ? 12 : step) - 1];
}

/* "You set disappearing messages to 1 day" / "Ann set …". */
std::string sdNoticeText(const Msg& m) {
    return (m.in ? peerName(m.peer) : std::string("You")) +
           " set disappearing messages to " + lxmfSelfDestructLabel(m.self_destruct);
}

/* A line the group itself wrote ("Ann added Bob"): drawn as a centred system
 * line, not a balloon. */
bool isGroupNotice(const Msg& m) {
    return m.in && !m.group_from.empty() && m.group_from == m.peer;
}

/* A hex id that names something: non-empty and not the all-zero unset value. */
bool hexSet(const std::string& h) {
    return !h.empty() && h.find_first_not_of('0') != std::string::npos;
}

/* A group copy of somebody else's message: its sender is not the conversation
 * peer (a notice from the group itself names the group). */
bool fromGroupMember(const Msg& m) {
    return m.in && hexSet(m.group_from) && m.group_from != m.peer;
}

/* A group names its writer by 3 bytes; until this account knows the member they
 * belong to, `group_from` is those 3 bytes followed by zeros. */
bool groupFromKnown(const std::string& from) {
    return from.size() == 32 && from.find_first_not_of('0', 6) != std::string::npos;
}

/* The "<name>: " a group puts in front of a member's text, for clients that know
 * nothing of groups. Returns the name and sets `body` to the text after it; an
 * absent prefix returns "" and leaves the whole text as the body. */
std::string splitGroupPrefix(const std::string& text, std::string& body) {
    body = text;
    size_t c = text.find(": ");
    if (c == std::string::npos || c == 0 || c > 64) return "";
    std::string pfx = text.substr(0, c);
    if (pfx.find('\n') != std::string::npos) return "";
    body = text.substr(c + 2);
    return pfx;
}

/* Who wrote a group copy, as this account knows them: its own contact's name,
 * else the name the group put in front of the text, else the short hash. */
std::string groupSenderName(const Msg& m, const std::string& prefix) {
    for (const char* f : { "nick", "display_name" }) {
        char k[112];
        snprintf(k, sizeof k, "s.lxmf.id.%d.contacts.%s.%s", g_id, m.group_from.c_str(), f);
        std::string n = storageGetStr(k, "");
        if (!n.empty()) return printable(n, true);
    }
    if (!prefix.empty()) return printable(prefix, true);
    return m.group_from.substr(0, 8);
}

/* A stable colour per sender, so a run of one member's messages reads as theirs. */
lv_color_t senderColor(const std::string& hash) {
    static const uint32_t kPal[] = { 0xE57373, 0xF0A04B, 0xD4C24A, 0x81C784,
                                     0x4DB6AC, 0x64B5F6, 0x9575CD, 0xF06292 };
    uint32_t h = 2166136261u;
    for (char c : hash) h = (h ^ (uint8_t)c) * 16777619u;
    return lv_color_hex(kPal[h % (sizeof kPal / sizeof kPal[0])]);
}

void refreshMsgs() {
    /* Load ONLY the open conversation's messages. Message bodies live in the
       per-conversation record store now; walking the whole "s.lxmf.id.N.msgs"
       prefix would load + decompress every conversation under CFG_LOCK on the
       LCD task — stalling the storage actor (the O(all-messages) refresh the
       structured-DB rework removes). The conversation LIST reads the maintained
       directory (contacts.*) instead; see rebuildList. */
    g_msgs.clear();
    if (g_id < 0 || g_curPeer.empty()) return;
    std::string prefix = g_msgsPrefix + "." + g_curPeer;
    storageForEach(prefix.c_str(), msgCb);
    /* A command this device sent a group (/leave, /info, …) is not something
     * we said: what the thread shows is the group's answer. */
    g_msgs.erase(std::remove_if(g_msgs.begin(), g_msgs.end(),
                                [](const Msg& m) {
                                    return m.status == LXMF_ST_DRAFT || m.command;
                                }),
                 g_msgs.end());
}

/* ---- announce catalogue: per-field records "lxmf.announces.<hex>.<field>" ---- */

void annCb(const char* key, const char* val) {
    const char* tail = key + (sizeof("lxmf.announces.") - 1);
    const char* dot = strchr(tail, '.');
    if (!dot) return;                    /* need <hex>.<field> */
    std::string hash(tail, dot - tail);
    const char* field = dot + 1;
    if (strchr(field, '.')) return;      /* leaf field only */
    /* Fields of one hash arrive contiguously (per-record store) → only the last
     * accumulator can match; O(1) per leaf instead of O(N). */
    Ann* a = (!g_anns.empty() && g_anns.back().hash == hash) ? &g_anns.back() : nullptr;
    if (!a) { g_anns.push_back(Ann{}); a = &g_anns.back(); a->hash = hash; }
    if      (!strcmp(field, "last")) a->last = val ? atol(val) : 0;
    else if (!strcmp(field, "name")) a->name = val ? printable(val, true) : std::string();
}

void refreshAnnounces() {
    g_anns.clear();
    storageForEach("lxmf.announces.", annCb);
    std::sort(g_anns.begin(), g_anns.end(),
              [](const Ann& a, const Ann& b) { return a.last > b.last; });
    g_annIx.clear();
    g_annIx.reserve(g_anns.size());
    for (size_t i = 0; i < g_anns.size(); i++) g_annIx.emplace(g_anns[i].hash, i);
}

/* ---- compose / send ---- */

/* `reply_to` is the message_id this message answers ("" = not a reply) and
 * `quote` the fragment of that message the user selected ("" = the message as a
 * whole, where each end draws the quote line from its own copy). */
void sendMessage(const std::string& peer, const std::string& text,
                 const std::string& reply_to = "", const std::string& quote = "") {
    if (g_id < 0 || !idReady(g_id) || peer.empty() || text.empty()) return;
    static unsigned seq = 0;
    char key[40];
    snprintf(key, sizeof key, "o_%u_%u", (unsigned)millis(), ++seq);
    char base[120];
    snprintf(base, sizeof base, "s.lxmf.id.%d.msgs.%s.%s", g_id, peer.c_str(), key);
    char k[200];
    long ts = (long)time(nullptr);
    auto setf = [&](const char* f, const char* v) {
        snprintf(k, sizeof k, "%s.%s", base, f);
        storageSet(k, v);
    };
    /* One atomic write: all fields plus the send sentinel land together, so the
       lxmf task never picks up a half-written message and the s.lxmf.id
       subscription fires once for the whole message instead of once per field. */
    storageBegin();
    setf("dir", "out");
    setf("peer", peer.c_str());
    setf("title", "");
    setf("content", text.c_str());
    if (!reply_to.empty()) {
        setf("reply_to", reply_to.c_str());
        if (!quote.empty()) setf("reply_quote", quote.c_str());
    }
    char ck[112];
    snprintf(ck, sizeof ck, "s.lxmf.id.%d.contacts.%s.self_destruct", g_id, peer.c_str());
    uint32_t sd = (uint32_t)storageGetInt(ck, 0);
    if (sd) {
        snprintf(k, sizeof k, "%s.self_destruct", base);
        storageSet(k, (int)sd);
    }
    /* Optimistic status: QUEUED (not draft) so the bubble appears the instant we
       send (renders as the "..." in-flight chip). The lxmf task drives it on. */
    snprintf(k, sizeof k, "%s.status", base);
    storageSet(k, (int)LXMF_ST_QUEUED);
    snprintf(k, sizeof k, "%s.ts", base);
    storageSet(k, (int)ts);
    /* Send sentinel (ephemeral): "<peer>/<key>". The lxmf task drives the stage. */
    char sentinel[48], payload[80];
    snprintf(sentinel, sizeof sentinel, "lxmf.id.%d.cmd.send", g_id);
    snprintf(payload, sizeof payload, "%s/%s", peer.c_str(), key);
    storageSet(sentinel, payload);
    storageEnd();

    /* Optimistic render: append the outgoing message to the in-RAM store now,
       on the lcd task, so onSend can draw the bubble immediately. Without this
       the bubble only appears once the storage write has round-tripped through
       the storage task and back via the change subscription — seconds under
       load. The eventual refreshMsgs() rebuilds g_msgs from storage and dedups
       on peer+key, so this entry is replaced in place rather than doubled. */
    Msg m;
    m.peer = peer; m.key = key; m.content = text; m.status = LXMF_ST_QUEUED;
    m.ts = ts; m.in = false;
    m.reply_to = reply_to;
    m.reply_quote = quote;
    m.self_destruct = sd;
    g_msgs.push_back(std::move(m));
}

/* Per-conversation compose drafts. `s_compose` is one reused textarea, so
 * switching threads would otherwise bleed the old draft into the new peer. Hold
 * the in-progress text in EPHEMERAL storage (lxmf.draft.<id>.<peer> — in-RAM,
 * mirrored, never flashed) so it reappears when you come back to that
 * conversation; the browser sees the same key for free. */
std::string draftKey(int n, const std::string& peer) {
    char k[96];
    snprintf(k, sizeof k, "lxmf.draft.%d.%s", n, peer.c_str());
    return k;
}
void saveDraft() {
    if (g_id < 0 || g_curPeer.empty() || !s_compose) return;
    const char* t = lv_textarea_get_text(s_compose);
    if (t && *t) storageSet(draftKey(g_id, g_curPeer).c_str(), t);
    else         storageUnset(draftKey(g_id, g_curPeer).c_str());
}
void loadDraft(const std::string& peer) {
    if (!s_compose) return;
    std::string d = (g_id >= 0) ? storageGetStr(draftKey(g_id, peer).c_str(), "") : "";
    lv_textarea_set_text(s_compose, d.c_str());
}

void onSend(lv_event_t*) {
    if (!s_compose || g_curPeer.empty()) return;
    if (g_id < 0 || !idReady(g_id)) return;   /* slot can't take it yet — sending is held */
    if (*groupEndedLine(g_curPeer)) return;    /* a group this account is no longer in */
    const char* t = lcdInputBoxText(s_compose);   /* trailing whitespace stripped */
    if (t && *t) {
        /* The reply the strip above the entry has been holding goes with this
         * message and no further. */
        sendMessage(g_curPeer, t, g_replyMid, g_replyQuote);
        cancelReply();
        lv_textarea_set_text(s_compose, "");
        storageUnset(draftKey(g_id, g_curPeer).c_str());   /* draft consumed by the send */
        rebuildThread();     /* draw the optimistic bubble now, not on the storage round-trip */
        /* Paint it NOW. The Send button happens to fire in the lcd loop's input
         * step, right before lv_timer_handler renders — the bubble shows at once.
         * Keyboard Enter fires inside the loop's aux-drain instead, and before
         * that drain finishes it is fed our own send's storage-change echoes
         * (each a full refreshMsgs + rebuildThread — seconds under load), so the
         * bubble only appeared after the storm. One inline refresh makes both
         * paths visually identical: bubble first, then the echoes. */
        lv_refr_now(nullptr);
        /* The message is gone, so the keys have nothing left to type into: they
         * go away and give the thread back the half of the screen they were
         * standing on, which is where the bubble just landed. Enter in the quick
         * field has already taken them down by the time this runs (the entry does
         * that for any submit); this is the Send button's half of the same rule,
         * and it costs nothing when they are already down. */
        lcdKeyboardClose();
        deferFocus(s_compose);   /* keep the cursor in the entry box for the next message */
        g_composeExpanded = false;               /* a send reverts to the quick field */
        applyComposeMode();
        scrollThreadBottom(false);               /* the shrink keeps the composer bottom at the screen bottom */
    }
}

void markRead(const std::string& peer) {
    /* Advance the per-conversation read watermark to the newest message and clear
       the maintained unread counter. Reads the newest ts from the directory
       (contacts.last_ts) rather than the message store, so it works before the
       conversation body is loaded. One or two writes, never O(messages). */
    char base[160];
    snprintf(base, sizeof base, "s.lxmf.id.%d.contacts.%s", g_id, peer.c_str());
    long newest = storageGetInt((std::string(base) + ".last_ts").c_str(), 0);
    storageBegin();
    if (newest > 0 && storageGetInt((std::string(base) + ".read_ts").c_str(), 0) < (int)newest)
        storageSet((std::string(base) + ".read_ts").c_str(), (int)newest);
    if (storageGetInt((std::string(base) + ".unread").c_str(), 0) != 0)
        storageSet((std::string(base) + ".unread").c_str(), 0);
    storageEnd();
}

/* ---- scrolling ---- */

/* The header down-chevron is a "there's more below" cue: shown only while the
 * view isn't already at the bottom. Re-checked on every scroll event (including
 * each animation frame, so an animated jump hides it as it lands). */
void updateThreadDownVis() {
    if (!s_threadDown || !s_msgList) return;
    if (lv_obj_get_scroll_bottom(s_msgList) <= 2)
        lv_obj_add_flag(s_threadDown, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_remove_flag(s_threadDown, LV_OBJ_FLAG_HIDDEN);
}

/* Conversation-link state to `peer`, as published ephemerally by the lxmf
 * task at lxmf.id.<n>.link.<peer>: "" (down), "establishing", or "active". */
std::string linkStateOf(const std::string& peer) {
    if (g_id < 0 || peer.empty()) return "";
    char k[80];
    snprintf(k, sizeof k, "lxmf.id.%d.link.%s", g_id, peer.c_str());
    return storageGetStr(k, "");
}

/* ---- runtime SVG icons (send / link / link-off, shipped to /fixed/icons) ---- */

/* Pixel sizes, scaled with the UI zoom. The link icon sits in the HDR_H header;
 * the send plane fills its 2-line button. */
int linkIconPx() { return lcdPx(18); }
int sendIconPx() { return lcdPx(22); }
/* reply / details / delete, in the popup a long press puts over a bubble. */
int actionIconPx() { return lcdPx(20); }
/* The group glyph: the tab bar's new-group button and a group's contact row. */
int groupIconPx() { return lcdPx(16); }

/* Point an lv_image at a runtime-rasterized icon, tinted to `col` (the rasters
 * are monochrome, so image-recolor at COVER paints the glyph shape any colour).
 * The raster loads off the lcd task: if it isn't cached yet, request it and
 * leave the slot as-is — the icon-settle timer / thread refresh re-applies once
 * it lands. */
void applyIcon(lv_obj_t* img, const char* base, int px, lv_color_t col) {
    if (!img) return;
    lv_obj_set_style_image_recolor(img, col, 0);
    lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
    const lv_image_dsc_t* dsc = lcdIconDsc(base, px);
    if (dsc) lv_image_set_src(img, dsc);
    else     lcdIconRequest(base, px);
}

/* Set the header link glyph for the open thread's peer: the chain when a link is
 * up (green active / amber establishing), the broken chain when it's down (grey).
 * Driven from openThread and every thread refresh, so it follows a link torn
 * down for any reason (the state key is re-derived by the lxmf task each second). */
void updateThreadLink() {
    if (!s_threadLink) return;
    std::string st = linkStateOf(g_curPeer);
    bool up = !st.empty();
    lv_color_t col = st == "active"       ? lv_color_hex(0x4abf6a)   /* green: open */
                   : st == "establishing" ? lv_color_hex(0xd6a12a)   /* amber: opening */
                                          : lv_color_hex(0x6a7280);  /* grey: down */
    applyIcon(s_threadLink, up ? "link" : "link-off", linkIconPx(), col);
}

/* Delivery ticks (tick-sent / tick-delivered / tick-read). Unlike the other
 * icons these are NOT recoloured: the pair's backing discs are painted in the
 * outbound bubble colour inside the SVG, so the seam between the two rings is
 * real bubble colour and the raster ships both tones. The viewBox is square and
 * the rings sit flush with its BOTTOM, which is what drops them onto the
 * timestamp's digits — flex centres the widget on the meta row's line box, and
 * that box sits high of the ink. Keeping the drop inside the asset keeps the
 * widget exactly the raster's size: nothing spills past the meta row, so no
 * partial redraw (a trackball pointer crossing the bubble, say) can repaint
 * over a tick without the tick being in the redraw. Raise or lower them by
 * moving the viewBox's y origin, not with a translate here. */
int tickIconPx() { return lcdPx(16); }

/* Point a tick widget at its raster, requesting it when the cache misses. The
 * basename rides in the widget's user_data, so a re-apply needs no other state. */
void applyTickIcon(lv_obj_t* img) {
    const char* base = (const char*)lv_obj_get_user_data(img);
    if (!base) return;
    const lv_image_dsc_t* dsc = lcdIconDsc(base, tickIconPx());
    if (dsc) lv_image_set_src(img, dsc);
    else     lcdIconRequest(base, tickIconPx());
}

/* Re-source every bubble's tick, for the window between a thread opening and
 * the rasters landing. The only lv_image in a meta row is a delivery tick. */
void applyBubbleTicks() {
    for (auto& r : g_bubbles) {
        if (!r.meta) continue;
        uint32_t n = lv_obj_get_child_count(r.meta);
        for (uint32_t i = 0; i < n; i++) {
            lv_obj_t* c = lv_obj_get_child(r.meta, (int32_t)i);
            if (lv_obj_check_type(c, &lv_image_class)) applyTickIcon(c);
        }
    }
}

/* Re-apply the thread's icons (send + header link + bubble ticks), requesting
 * any not yet rasterized. Returns true once every icon this screen needs is
 * cached, so the settle timer can stop. Both link variants and both tick
 * variants are warmed so a state change is instant. */
bool applyThreadIcons() {
    if (s_sendIcon) applyIcon(s_sendIcon, "send", sendIconPx(), lv_color_white());
    updateThreadLink();
    applyBubbleTicks();
    lcdIconRequest("link", linkIconPx());
    lcdIconRequest("link-off", linkIconPx());
    lcdIconRequest("tick-sent", tickIconPx());
    lcdIconRequest("tick-delivered", tickIconPx());
    /* The long-press actions are built on the press and never re-sourced, so
     * their three icons are warmed here with the rest of the screen's. */
    lcdIconRequest("reply", actionIconPx());
    lcdIconRequest("info", actionIconPx());
    lcdIconRequest("trash", actionIconPx());
    bool timers = true;
    for (int s = 1; s <= 12; s++) {
        lcdIconRequest(sdIconName(s), tickIconPx());
        timers = timers && lcdIconReady(sdIconName(s), tickIconPx());
    }
    return timers
        && lcdIconReady("send", sendIconPx())
        && lcdIconReady("link", linkIconPx())
        && lcdIconReady("link-off", linkIconPx())
        && lcdIconReady("tick-sent", tickIconPx())
        && lcdIconReady("tick-delivered", tickIconPx())
        && lcdIconReady("reply", actionIconPx())
        && lcdIconReady("info", actionIconPx())
        && lcdIconReady("trash", actionIconPx());
}

/* Icons rasterize off-task, so they may not be ready the instant a thread opens.
 * Tick a short settle after open, re-applying until all land (or a safety cap),
 * then stop — no dependency on the async loader callback (launcher-owned). */
lv_timer_t* g_iconSettle = nullptr;
int         g_iconSettleTicks = 0;
void iconSettleCb(lv_timer_t* t) {
    if (applyThreadIcons() || ++g_iconSettleTicks >= 40) {   /* ~3.2 s cap */
        lv_timer_delete(t);
        g_iconSettle = nullptr;
    }
}
void startIconSettle() {
    if (g_iconSettle) lv_timer_delete(g_iconSettle);
    g_iconSettleTicks = 0;
    g_iconSettle = lv_timer_create(iconSettleCb, 80, nullptr);
}

/* The board flips the ephemeral sys.standby key around lcdScreenSleep/Wake. */
bool lcdAwake()      { return storageGetInt("sys.standby", 0) == 0; }
bool threadAtBottom(){ return s_msgList && lv_obj_get_scroll_bottom(s_msgList) <= 4; }
/* "Actively reading": the thread is open and awake with the newest messages in
 * view — the condition under which an arriving message stays marked read. */
bool threadReading() {
    return s_thread && !lv_obj_has_flag(s_thread, LV_OBJ_FLAG_HIDDEN)
        && !g_curPeer.empty() && lcdAwake() && threadAtBottom();
}

void scrollThreadBottom(bool anim) {
    if (!s_msgList) return;
    /* Keep the compose entry pinned to the screen bottom. When the content is
     * shorter than the viewport — a new/short thread, or a bubble that just shrank
     * (a delivered receipt hugging its timestamp onto the last line) — scrolling
     * alone can't pull the entry down: there's no scroll range, so it floats in
     * mid-air. Reset any prior spacer, measure the gap between the entry's bottom
     * and the viewport's, and absorb it with a top spacer so the two always meet.
     * Only the newest page carries the composer; on a history page (entry hidden)
     * we leave the base pad and just scroll. */
    lv_obj_set_style_pad_top(s_msgList, THREAD_PAD_TOP, 0);
    lv_obj_update_layout(s_msgList);
    if (s_comp && !lv_obj_has_flag(s_comp, LV_OBJ_FLAG_HIDDEN)) {
        lv_area_t la, ca;
        lv_obj_get_coords(s_msgList, &la);
        lv_obj_get_coords(s_comp, &ca);
        int32_t slack = la.y2 - ca.y2;   /* >0 ⇒ the entry's bottom floats above the viewport's */
        if (slack > 0) {
            lv_obj_set_style_pad_top(s_msgList, THREAD_PAD_TOP + slack, 0);
            lv_obj_update_layout(s_msgList);
        }
    }
    lv_obj_scroll_to_y(s_msgList, LV_COORD_MAX, anim ? LV_ANIM_ON : LV_ANIM_OFF);
    updateThreadDownVis();   /* instant jumps land now; animated ones keep updating per frame */
}

/* Back to the newest, in view. The resident page is always the newest messages, so
 * this is just: hide the history overlay (instant — the resident stayed built) and
 * scroll to the bottom. Typing does this so a keystroke — which the always-focused
 * compose receives even while the overlay covers it — lands the message in view. */
void threadSnapNewest() {
    closeHistory();
    scrollThreadBottom(false);
}

/* ---- navigation ---- */

void showContacts() {
    closeInfo();                            /* a leftover info page would sit on top */
    closeGroupPage();                       /* …and so would a group page */
    rememberThreadPos();                   /* before the overlay goes — it may be what's on screen */
    closeHistory();                         /* don't leave the overlay up for the next open */
    lcdProgramFullscreen(false);            /* status bar back for the list screen */
    if (s_thread) lv_obj_add_flag(s_thread, LV_OBJ_FLAG_HIDDEN);
    if (s_idpick) lv_obj_add_flag(s_idpick, LV_OBJ_FLAG_HIDDEN);
    if (s_contacts) {
        /* Just REVEAL the list that stayed built underneath the thread — leaving a
           conversation is an instant visibility flip, no rebuild. Anything that
           changed while the thread was open is folded in by the deferred refresh
           below (cheap now: the list reads the directory, not the message store),
           so the reveal never blocks on a walk. */
        lv_obj_remove_flag(s_contacts, LV_OBJ_FLAG_HIDDEN);
        setActiveTab(g_activeTab, /*keepScroll=*/true);   /* returning from a conv keeps the list position */
    }
    saveDraft();                            /* hold the in-progress text for this conversation */
    g_curPeer.clear();
    /* Only rebuild when needed: a fresh open / identity switch (the list was built
     * for a different identity, or never) must render; a change that arrived while
     * away (g_listDirty) must fold in; but a plain return from a conversation is a
     * pure visibility flip — no rebuild, no scroll change. */
    if (g_listBuiltId != g_id) g_listDirty = true;
    scheduleRefresh();
}

/* ---- thread pagination + deferred load ---- */

void showLoading(bool on) {
    if (s_loading) { if (on) lv_obj_remove_flag(s_loading, LV_OBJ_FLAG_HIDDEN);
                     else     lv_obj_add_flag(s_loading, LV_OBJ_FLAG_HIDDEN); }
    if (on) {   /* the page buttons + compose never show over the placeholder */
        if (s_earlierBtn) lv_obj_add_flag(s_earlierBtn, LV_OBJ_FLAG_HIDDEN);
        if (s_newerBtn)   lv_obj_add_flag(s_newerBtn,   LV_OBJ_FLAG_HIDDEN);
        if (s_comp)       lv_obj_add_flag(s_comp,       LV_OBJ_FLAG_HIDDEN);   /* re-shown by updatePageButtons after render */
    }
}

/* Show/hide + label the earlier/newer affordances for the current window. The
 * compose row lives at the bottom of the scroll stream and shows only on the
 * newest page — a history page (paged back) has no composer. */
void updatePageButtons(size_t total) {
    if (s_comp) { if (g_atNewest) lv_obj_remove_flag(s_comp, LV_OBJ_FLAG_HIDDEN);
                  else            lv_obj_add_flag(s_comp, LV_OBJ_FLAG_HIDDEN); }
    applyReplyBar();   /* rides with the composer: a history page has neither */
    if (s_earlierBtn) { if (g_winLo > 0) lv_obj_remove_flag(s_earlierBtn, LV_OBJ_FLAG_HIDDEN);
                        else              lv_obj_add_flag(s_earlierBtn, LV_OBJ_FLAG_HIDDEN); }
    if (s_newerBtn && s_newerLbl) {
        if (g_winHi < total) {
            char b[40];
            snprintf(b, sizeof b, LV_SYMBOL_DOWN "  %u newer", (unsigned)(total - g_winHi));
            lv_label_set_text(s_newerLbl, b);
            lv_obj_remove_flag(s_newerBtn, LV_OBJ_FLAG_HIDDEN);
        } else lv_obj_add_flag(s_newerBtn, LV_OBJ_FLAG_HIDDEN);
    }
}

/* The row widget of a rendered bubble, by record key. Null if that message isn't
 * in the rendered window (a different page, deleted, evicted). */
lv_obj_t* bubbleRow(const std::vector<BubbleRef>& refs, const std::string& key) {
    if (key.empty()) return nullptr;
    for (auto& r : refs) {
        if (r.mid != key || !r.meta || !lv_obj_is_valid(r.meta)) continue;
        return lv_obj_get_parent(lv_obj_get_parent(r.meta));   /* meta → bubble → row */
    }
    return nullptr;
}

/* Hold g_anchorMid at the top of the viewport across a paging rebuild (so
 * "load earlier" doesn't jump you). Falls back to the bottom if it's gone. */
void scrollToAnchor() {
    if (!s_msgList) return;
    lv_obj_update_layout(s_msgList);
    lv_obj_t* row = bubbleRow(g_bubbles, g_anchorMid);
    if (!row) { scrollThreadBottom(false); return; }
    lv_obj_scroll_to_y(s_msgList, lv_obj_get_y(s_bubbles) + lv_obj_get_y(row), LV_ANIM_OFF);
    updateThreadDownVis();
}

/* Record where the open conversation is being read, so reopening it lands there:
 * the message at the top of the viewport — of the history overlay when that is
 * what's on screen, since that is what the reader is looking at.
 *
 * At the newest with nothing below, nothing is recorded: the conversation should
 * then open on whatever has arrived since, which is what "no entry" means. */
void rememberThreadPos() {
    if (g_curPeer.empty()) return;
    bool hist = s_histWrap && !lv_obj_has_flag(s_histWrap, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t* list = hist ? s_histList : s_msgList;
    lv_obj_t* bubs = hist ? s_histBubbles : s_bubbles;
    const std::vector<BubbleRef>& refs = hist ? g_histRefs : g_bubbles;
    if (!list || !bubs) return;
    if (!hist && g_atNewest && lv_obj_get_scroll_bottom(list) <= 2) {
        g_leftAt.erase(g_curPeer);
        return;
    }
    int32_t top = lv_obj_get_scroll_y(list), bubOff = lv_obj_get_y(bubs);
    std::string mid;
    for (auto& r : refs) {
        if (!r.meta || !lv_obj_is_valid(r.meta)) continue;
        lv_obj_t* row = lv_obj_get_parent(lv_obj_get_parent(r.meta));
        if (!row) continue;
        if (bubOff + lv_obj_get_y(row) > top + 1) break;   /* render order: first row below the top */
        mid = r.mid;
    }
    if (mid.empty() && !refs.empty()) mid = refs.front().mid;   /* scrolled above the first bubble */
    if (mid.empty()) g_leftAt.erase(g_curPeer);
    else             g_leftAt[g_curPeer] = mid;
}

void threadRenderCb(lv_timer_t*) {
    g_threadLoadTimer = nullptr;
    if (g_curPeer.empty()) return;
    size_t anchorIx = SIZE_MAX;        /* where the remembered message sits in the conversation */
    if (g_needMsgLoad) {
        refreshMsgs();                 /* the heavy per-conversation record load */
        markRead(g_curPeer);
        g_needMsgLoad = false;
        size_t total = 0;
        for (auto& m : g_msgs) {
            if (m.peer != g_curPeer) continue;
            if (!g_anchorMid.empty() && m.key == g_anchorMid) anchorIx = total;
            total++;
        }
        g_atNewest = true;
        g_winHi = total;
        g_winLo = total > PAGE_SIZE ? total - PAGE_SIZE : 0;   /* newest page */
    }
    showLoading(false);
    rebuildThread();                   /* renders the window + sets the page buttons */
    /* Land where the conversation was left. Within the newest page the paging
     * anchor does it; older than that means it was being read in the history
     * overlay, so bring the overlay back up on the page holding it. A message
     * that is no longer there (deleted, evicted) leaves anchorIx unset and falls
     * through to the newest, as does a conversation left at the newest. */
    if (g_scrollAfter != 1)              scrollThreadBottom(false);
    else if (anchorIx != SIZE_MAX && anchorIx < g_winLo) openHistoryAt(anchorIx, g_anchorMid);
    else                                 scrollToAnchor();
    g_anchorMid.clear();
}

/* Reveal the placeholder + defer the heavy load/render one loop turn so the shell
 * paints immediately (used by open + load-earlier/newer). */
void beginThreadLoad() {
    if (!s_bubbles) return;
    lv_obj_clean(s_bubbles);
    g_bubbles.clear();
    g_linkTargets.clear();
    g_dateSeps.clear();
    if (s_stickyDate) lv_obj_add_flag(s_stickyDate, LV_OBJ_FLAG_HIDDEN);
    if (s_sdWarn)     lv_obj_add_flag(s_sdWarn, LV_OBJ_FLAG_HIDDEN);
    /* Drop any composer-pin spacer left by the prior thread (scrollThreadBottom),
     * else it shifts the centred "<loading conversation>" placeholder downward. */
    if (s_msgList) lv_obj_set_style_pad_top(s_msgList, THREAD_PAD_TOP, 0);
    showLoading(true);
    lv_refr_now(nullptr);              /* paint shell + placeholder before the heavy work */
    if (g_threadLoadTimer) lv_timer_delete(g_threadLoadTimer);
    g_threadLoadTimer = lv_timer_create(threadRenderCb, 20, nullptr);
    lv_timer_set_repeat_count(g_threadLoadTimer, 1);
}

size_t threadTotal() {
    size_t total = 0; for (auto& m : g_msgs) if (m.peer == g_curPeer) total++;
    return total;
}

/* The resident page's "load earlier" opens the history overlay (the resident stays
 * pinned to newest). */
void onLoadEarlier(lv_event_t*) { openHistory(); }

void onLoadNewer(lv_event_t*) {
    size_t total = threadTotal();
    if (g_winHi >= total) return;
    g_anchorMid = g_bubbles.empty() ? std::string() : g_bubbles.back().mid;
    g_winHi += PAGE_SIZE;
    if (g_winHi >= total || total - g_winHi <= PAGE_MIN) g_winHi = total;   /* snap: no runt page */
    g_atNewest = (g_winHi >= total);
    if (g_winHi - g_winLo > MAXSPAN) g_winLo = g_winHi - MAXSPAN;
    g_scrollAfter = g_atNewest ? 0 : 1;                        /* newest → bottom; else keep the join */
    g_needMsgLoad = false;
    beginThreadLoad();
}

/* Reflect the compose mode onto the widgets. Two states:
 *   collapsed: 1–4 line quick field, expand pill ↑ on the LEFT, Enter sends.
 *   expanded:  8-line composer — fewer on a panel with no room for eight above
 *              the keyboard, which the entry settles for itself — collapse pill
 *              ↓ + Send on the RIGHT, Enter = newline.
 * Either pill toggles the mode; a send reverts to collapsed.
 *
 * The mode means the same thing on every device: the on-screen keyboard types
 * into this field like any other keyboard does, so Enter there has to be a
 * newline sometimes and a send the rest of the time, exactly as it does under
 * real keys. */
void applyComposeMode() {
    if (!s_compose) return;
    lcdInputBoxSetLines(s_compose, g_composeExpanded ? 8 : 1, g_composeExpanded ? 8 : 4);
    lcdInputBoxSetSubmitOnEnter(s_compose, !g_composeExpanded);   /* expanded → Enter = newline */
    /* Left expand pill only when collapsed; right collapse pill + Send only when
     * expanded. */
    auto show = [](lv_obj_t* o, bool on) {
        if (!o) return;
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    show(s_composePill,  !g_composeExpanded);
    show(s_collapsePill,  g_composeExpanded);
    show(s_send,          g_composeExpanded);
    /* The controls column is not sized here: it rides the entry's own height,
     * whatever sets it (see the size binding where the column is built). */
}

void buildThreadShell() {
    s_thread = lv_obj_create(s_layer);
    lv_obj_remove_style_all(s_thread);
    lv_obj_set_size(s_thread, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_thread, lv_color_hex(0x10141a), 0);
    lv_obj_set_style_bg_opa(s_thread, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(s_thread, LV_FLEX_FLOW_COLUMN);

    /* Header: back chevron + peer name + (conditional) scroll-to-bottom
     * chevron. The bar itself is a tap target too — anywhere that isn't one of
     * the clickable chevrons (they win their own hit-test) opens the contact
     * info page, mirroring the web thread header. */
    lv_obj_t* hdr = lv_obj_create(s_thread);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, lv_pct(100), HDR_H);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x222b38), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_add_flag(hdr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hdr, [](lv_event_t*) {
        if (!g_curPeer.empty()) showInfo(g_curPeer);
    }, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* back = mkLabel(hdr, LV_SYMBOL_LEFT, lv_color_white());
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(back, 12);
    lv_obj_add_event_cb(back, [](lv_event_t*) { showContacts(); }, LV_EVENT_CLICKED, nullptr);

    s_threadName = mkLabel(hdr, "", lv_color_white());
    lv_obj_align(s_threadName, LV_ALIGN_LEFT_MID, 28, 0);

    /* Link indicator/toggle, pinned rightmost: the chain icon (green=open,
     * amber=establishing) or the broken chain (grey=down), matching the web
     * header. Tapping opens the link when down, closes it when up (writes the
     * cmd.link_open/link_close sentinel the lxmf task consumes). The glyph is a
     * runtime-rasterized SVG (updateThreadLink sets src + recolour). */
    s_threadLink = lv_image_create(hdr);
    lv_obj_set_size(s_threadLink, linkIconPx(), linkIconPx());
    lv_obj_align(s_threadLink, LV_ALIGN_RIGHT_MID, -6, 0);
    lv_obj_add_flag(s_threadLink, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_threadLink, 12);
    lv_obj_add_event_cb(s_threadLink, [](lv_event_t*) {
        if (g_id < 0 || g_curPeer.empty()) return;
        bool up = !linkStateOf(g_curPeer).empty();
        char sentinel[48];
        snprintf(sentinel, sizeof sentinel, "lxmf.id.%d.cmd.%s",
                 g_id, up ? "link_close" : "link_open");
        storageSet(sentinel, g_curPeer.c_str());
    }, LV_EVENT_CLICKED, nullptr);

    /* Scroll-to-bottom chevron, 20 px clear of the link icon (only shown when the
     * view isn't already at the bottom). */
    s_threadDown = mkLabel(hdr, LV_SYMBOL_DOWN, lv_color_hex(0xc0c8d0));
    lv_obj_align(s_threadDown, LV_ALIGN_RIGHT_MID, -(6 + linkIconPx() + 20), 0);
    lv_obj_add_flag(s_threadDown, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_threadDown, 12);
    lv_obj_add_event_cb(s_threadDown, [](lv_event_t*) { closeHistory(); scrollThreadBottom(true); }, LV_EVENT_CLICKED, nullptr);

    /* Signal bars for this conversation, left of the scroll-down chevron: the
     * peer's own direct signal when we've seen one, else the gateway signal.
     * Hidden until updateThreadSignal() finds a sample. */
    s_threadSig = makeSignalBars(hdr);
    lv_obj_align(s_threadSig, LV_ALIGN_RIGHT_MID, -(6 + linkIconPx() + 20 + 24), 0);
    lv_obj_add_flag(s_threadSig, LV_OBJ_FLAG_HIDDEN);
    updateThreadSignal();

    /* Scroll area (grows to fill): the bubble column only. The compose row is a
     * sibling below it (not a child), so it stays pinned to the bottom. */
    s_msgList = lv_obj_create(s_thread);
    lv_obj_remove_style_all(s_msgList);
    lv_obj_set_width(s_msgList, lv_pct(100));
    lv_obj_set_flex_grow(s_msgList, 1);
    lv_obj_set_flex_flow(s_msgList, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(s_msgList, 4, 0);
    lv_obj_set_style_pad_ver(s_msgList, 1, 0);
    lv_obj_set_style_pad_row(s_msgList, 1, 0);
    /* A scroll takes the message actions away with it: they are anchored to a
     * bubble, and scrolling is how you leave that bubble. */
    lv_obj_add_event_cb(s_msgList, [](lv_event_t*) {
        updateThreadDownVis(); updateStickyDate(); updateSdWarn(); dismissMsgActions();
    }, LV_EVENT_SCROLL, nullptr);

    /* Floating sticky date pill, pinned just under the header (a child of the
     * thread, not the scroll list, so it stays put while messages scroll). Shown
     * during scroll when no inline separator is at the top; fades after 2 s. */
    s_stickyDate = lv_obj_create(s_thread);
    lv_obj_remove_style_all(s_stickyDate);
    lv_obj_add_flag(s_stickyDate, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(s_stickyDate, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(s_stickyDate, LV_ALIGN_TOP_MID, 0, HDR_H + 3);
    lv_obj_set_style_bg_color(s_stickyDate, lv_color_hex(0xffffcc), 0);   /* pale yellow, distinct */
    lv_obj_set_style_bg_opa(s_stickyDate, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_stickyDate, 4, 0);
    lv_obj_set_style_pad_hor(s_stickyDate, 10, 0);
    lv_obj_set_style_pad_ver(s_stickyDate, 2, 0);
    lv_obj_remove_flag(s_stickyDate, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_stickyDate, LV_OBJ_FLAG_HIDDEN);
    s_stickyLbl = mkLabel(s_stickyDate, "", lv_color_black());
    lv_obj_set_style_text_font(s_stickyLbl, kFontSmall, 0);

    /* "<peer> does not support disappearing messages": floats under the header
     * while a message that came without the timer is on screen, once however
     * many of them are. */
    s_sdWarn = lv_obj_create(s_thread);
    lv_obj_remove_style_all(s_sdWarn);
    lv_obj_add_flag(s_sdWarn, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(s_sdWarn, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_sdWarn, lv_pct(95), 0);
    lv_obj_align(s_sdWarn, LV_ALIGN_TOP_MID, 0, HDR_H + 3);
    lv_obj_set_style_bg_color(s_sdWarn, lv_color_hex(0x5a4a1a), 0);
    lv_obj_set_style_bg_opa(s_sdWarn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_sdWarn, 4, 0);
    lv_obj_set_style_pad_hor(s_sdWarn, 8, 0);
    lv_obj_set_style_pad_ver(s_sdWarn, 2, 0);
    lv_obj_remove_flag(s_sdWarn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_sdWarn, LV_OBJ_FLAG_HIDDEN);
    s_sdWarnLbl = mkLabel(s_sdWarn, "", lv_color_hex(0xffe08a));
    lv_obj_set_style_text_font(s_sdWarnLbl, kFontSmall, 0);
    lv_label_set_long_mode(s_sdWarnLbl, LV_LABEL_LONG_WRAP);

    /* "Load earlier messages" — first child of the scroll area, above the bubbles;
     * shown only when the window doesn't reach the oldest message. */
    s_earlierBtn = lv_button_create(s_msgList);
    lv_obj_remove_style_all(s_earlierBtn);
    lv_obj_set_width(s_earlierBtn, lv_pct(100));
    lv_obj_set_height(s_earlierBtn, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_earlierBtn, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(s_earlierBtn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_earlierBtn, 4, 0);
    lv_obj_set_style_pad_ver(s_earlierBtn, 9, 0);
    lv_obj_set_style_margin_ver(s_earlierBtn, 2, 0);
    lv_obj_remove_flag(s_earlierBtn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_earlierBtn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_center(mkLabel(s_earlierBtn, LV_SYMBOL_UP "  Load earlier messages", lv_color_hex(0xc0c8d0)));
    lv_obj_add_event_cb(s_earlierBtn, onLoadEarlier, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_earlierBtn);

    s_bubbles = lv_obj_create(s_msgList);
    lv_obj_remove_style_all(s_bubbles);
    lv_obj_set_width(s_bubbles, lv_pct(100));
    lv_obj_set_height(s_bubbles, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_bubbles, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_bubbles, 1, 0);
    lv_obj_remove_flag(s_bubbles, LV_OBJ_FLAG_SCROLLABLE);

    /* "▼ N newer messages" — last child, below the bubbles; shown only while the
     * window is paged back off the newest message. */
    s_newerBtn = lv_button_create(s_msgList);
    lv_obj_remove_style_all(s_newerBtn);
    lv_obj_set_width(s_newerBtn, lv_pct(100));
    lv_obj_set_height(s_newerBtn, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_newerBtn, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(s_newerBtn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_newerBtn, 4, 0);
    lv_obj_set_style_pad_ver(s_newerBtn, 9, 0);
    lv_obj_set_style_margin_ver(s_newerBtn, 2, 0);
    lv_obj_remove_flag(s_newerBtn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_newerBtn, LV_OBJ_FLAG_HIDDEN);
    s_newerLbl = mkLabel(s_newerBtn, LV_SYMBOL_DOWN "  newer", lv_color_hex(0xc0c8d0));
    lv_obj_center(s_newerLbl);
    lv_obj_add_event_cb(s_newerBtn, onLoadNewer, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_newerBtn);

    /* Loading placeholder — floating (out of the flex flow), centered over the
     * scroll area; shown while the deferred load/render runs. */
    s_loading = mkLabel(s_msgList, "<loading conversation>", lv_color_hex(0x8a93a0));
    lv_obj_add_flag(s_loading, LV_OBJ_FLAG_FLOATING);
    lv_obj_center(s_loading);
    lv_obj_add_flag(s_loading, LV_OBJ_FLAG_HIDDEN);

    /* Reply strip — directly above the entry, in the same scroll stream, so what
     * the next message answers sits where that message itself will end up.
     * Hidden until there is a reply to show (applyReplyBar). */
    s_replyBar = lv_obj_create(s_msgList);
    lv_obj_remove_style_all(s_replyBar);
    lv_obj_set_width(s_replyBar, lv_pct(100));
    lv_obj_set_height(s_replyBar, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_replyBar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_replyBar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_color(s_replyBar, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(s_replyBar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_replyBar, 4, 0);
    lv_obj_set_style_border_color(s_replyBar, lv_color_hex(0x78aa8c), 0);
    lv_obj_set_style_border_width(s_replyBar, lcdPx(2), 0);
    lv_obj_set_style_border_side(s_replyBar, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_pad_all(s_replyBar, lcdPx(3), 0);
    lv_obj_set_style_margin_hor(s_replyBar, 4, 0);
    lv_obj_set_style_pad_column(s_replyBar, 4, 0);
    lv_obj_remove_flag(s_replyBar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_replyBar, LV_OBJ_FLAG_HIDDEN);
    {
        lv_obj_t* col = lv_obj_create(s_replyBar);
        lv_obj_remove_style_all(col);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
        s_replyWho = lv_label_create(col);
        lv_obj_set_style_text_font(s_replyWho, kFontSmall, 0);
        lv_obj_set_style_text_color(s_replyWho, lv_color_hex(0x9fc3ae), 0);
        lv_label_set_text(s_replyWho, "");
        s_replyLbl = lv_label_create(col);
        lv_obj_set_style_text_font(s_replyLbl, kFontSmall, 0);
        lv_obj_set_style_text_color(s_replyLbl, lv_color_hex(0xbdbdbd), 0);
        lv_label_set_long_mode(s_replyLbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_replyLbl, lv_pct(100));
        lv_label_set_text(s_replyLbl, "");
        /* (x) — abandons the reply and keeps whatever is typed. */
        lv_obj_t* x = mkLabel(s_replyBar, LV_SYMBOL_CLOSE, lv_color_hex(0x9a9a9a));
        lv_obj_add_flag(x, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(x, 10);
        lv_obj_add_event_cb(x, [](lv_event_t*) { cancelReply(); }, LV_EVENT_CLICKED, nullptr);
    }

    /* Compose row — the LAST item in the scroll stream (part of the messages, not a
     * pinned bar), so it scrolls with them and is simply hidden on a history page
     * (see updatePageButtons). The entry fills the width with the controls stacked
     * to its right (vertical space is precious). Collapsed: just the expand pill
     * right of the 1–4 line field. Expanded: the collapse pill above a 2×-height
     * Send, both right of the 8-line composer. A little spacing sets it off from
     * the bubbles; drag-bar clearance below. A click anywhere in the
     * row focuses the entry (the whole field is the target, not just its text). */
    s_comp = lv_obj_create(s_msgList);
    lv_obj_t* comp = s_comp;
    lv_obj_remove_style_all(comp);
    lv_obj_set_width(comp, lv_pct(100));
    lv_obj_set_height(comp, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(comp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(comp, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_top(comp, 2 * (2 + lcdPx(3)), 0);   /* a little spacing above — no divider */
    lv_obj_set_style_pad_bottom(comp, lcdPx(12), 0);
    lv_obj_set_style_pad_hor(comp, 4, 0);
    lv_obj_set_style_pad_column(comp, 4, 0);
    lv_obj_remove_flag(comp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(comp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(comp, [](lv_event_t*) { lcdInputBoxActivate(s_compose); }, LV_EVENT_CLICKED, nullptr);

    int32_t btnW = lcdPx(32);   /* shared width of the expand / collapse pills and the round Send */

    /* Expand pill on the LEFT of the entry — shown only when collapsed. Tapping it
     * grows the quick field into the 8-line composer (whose own collapse pill then
     * lives on the RIGHT, by Send). Content-width, level with the first line. */
    s_composePill = lv_button_create(comp);
    lv_obj_remove_style_all(s_composePill);
    lv_obj_set_size(s_composePill, btnW, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_composePill, lv_color_hex(0x2a313a), 0);
    lv_obj_set_style_bg_opa(s_composePill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_composePill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_ver(s_composePill, 3, 0);
    lv_obj_set_ext_click_area(s_composePill, 8);
    lv_obj_remove_flag(s_composePill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(mkLabel(s_composePill, LV_SYMBOL_UP, lv_color_hex(0xc0c8d0)));
    lv_obj_add_event_cb(s_composePill, [](lv_event_t*) {
        g_composeExpanded = true;                 /* quick(1–4) → 8-line composer */
        applyComposeMode();
        scrollThreadBottom(false);                /* keep the composer's bottom at the screen bottom */
    }, LV_EVENT_CLICKED, nullptr);

    /* Entry (middle, grows to fill the width). Device text behaviours (caret-arrow
     * mode, double-space → ". ", trailing-trim). Keeps keypad focus for the thread's
     * life so typing always lands here, wherever the reader scrolled. */
    s_compose = lcdInputBoxCreate(comp, 1, 4);
    lv_textarea_set_placeholder_text(s_compose, "LXMF Message");
    lv_obj_set_style_text_font(s_compose, kFont, 0);
    lv_obj_set_style_pad_ver(s_compose, 1, 0);
    lv_obj_set_style_pad_hor(s_compose, 4, 0);
    lv_obj_set_flex_grow(s_compose, 1);
    /* Any click in the compose row focuses the entry: the entry bubbles its clicks
     * up to comp (whose handler focuses), and comp catches the bare areas directly,
     * so the WHOLE row — not just the entry's text — is the focus target. The pill
     * and Send don't bubble, so they keep their own actions. */
    lv_obj_add_flag(s_compose, LV_OBJ_FLAG_EVENT_BUBBLE);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_compose);
    lv_obj_add_event_cb(s_compose, onSend, LV_EVENT_READY, nullptr);                 /* Enter = Send (quick field) */
    /* Typing snaps the view to newest. Deferred to after the input box finishes its
     * own value-changed edit (the double-space → ". " rewrite deletes/re-adds
     * chars): a synchronous scroll here would relayout reentrantly mid-edit. */
    lv_obj_add_event_cb(s_compose, [](lv_event_t*) {
        lv_async_call([](void*) { threadSnapNewest(); }, nullptr);
    }, LV_EVENT_VALUE_CHANGED, nullptr);

    /* Controls column on the RIGHT — the collapse pill on top, the round Send below
     * it, distributed top-and-bottom (SPACE_BETWEEN). Both show only when expanded
     * (the left expand pill takes over when collapsed). Not in the input group;
     * the compose keeps keypad focus for the thread's life. */
    lv_obj_t* rc = lv_obj_create(comp);
    s_rc = rc;
    lv_obj_remove_style_all(rc);
    lv_obj_set_size(rc, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(rc, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(rc, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(rc, LV_OBJ_FLAG_SCROLLABLE);

    /* THE COLUMN RIDES THE ENTRY. Its height is bound to the entry's, so the
     * collapse pill sits on the entry's top edge and Send on its bottom however
     * the entry came by that height — the expand toggle, a line typed into it, or
     * the cap that keeps a grown field on the screen with the keyboard up. A
     * height copied at the moment the mode changes is right until the next thing
     * resizes the entry; a binding is right always, and nothing that resizes the
     * entry has to know this column exists. */
    lv_obj_add_event_cb(s_compose, [](lv_event_t*) {
        if (s_rc && s_compose && lv_obj_is_valid(s_rc) && lv_obj_is_valid(s_compose))
            lv_obj_set_height(s_rc, lv_obj_get_height(s_compose));
    }, LV_EVENT_SIZE_CHANGED, nullptr);

    /* Collapse pill (↓): shrinks the 8-line composer back to the quick field. */
    s_collapsePill = lv_button_create(rc);
    lv_obj_remove_style_all(s_collapsePill);
    lv_obj_set_size(s_collapsePill, btnW, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_collapsePill, lv_color_hex(0x2a313a), 0);
    lv_obj_set_style_bg_opa(s_collapsePill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_collapsePill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_ver(s_collapsePill, 3, 0);
    lv_obj_set_ext_click_area(s_collapsePill, 8);
    lv_obj_remove_flag(s_collapsePill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(mkLabel(s_collapsePill, LV_SYMBOL_DOWN, lv_color_hex(0xc0c8d0)));
    lv_obj_add_event_cb(s_collapsePill, [](lv_event_t*) {
        g_composeExpanded = false;                /* 8-line composer → quick(1–4) */
        applyComposeMode();
        scrollThreadBottom(false);                /* keep the composer's bottom at the screen bottom (no anim) */
    }, LV_EVENT_CLICKED, nullptr);

    /* Send button: the white paper-plane on a blue fill (no text label), a full
     * circle of the shared width. The icon is a runtime-rasterized SVG, set/tinted
     * by applyThreadIcons once it lands. */
    s_send = lv_button_create(rc);
    lv_obj_set_style_pad_all(s_send, 0, 0);
    lv_obj_set_size(s_send, btnW, btnW);                            /* round: diameter = width */
    lv_obj_set_style_radius(s_send, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_send, lv_color_hex(0x2f80ed), 0);   /* blue */
    lv_obj_set_style_bg_opa(s_send, LV_OPA_COVER, 0);
    s_sendIcon = lv_image_create(s_send);
    lv_obj_set_size(s_sendIcon, sendIconPx(), sendIconPx());
    lv_obj_center(s_sendIcon);
    applyIcon(s_sendIcon, "send", sendIconPx(), lv_color_white());
    lv_obj_add_event_cb(s_send, onSend, LV_EVENT_CLICKED, nullptr);

    applyComposeMode();   /* start collapsed: quick field, no Send, pill ↑, Enter sends */

    /* History overlay — a second scroll page, a grow-sibling of s_msgList. Hidden
     * until "load earlier"; showing it hides the resident (which stays built, so
     * closing is instant). It carries no composer. */
    s_histWrap = lv_obj_create(s_thread);
    lv_obj_remove_style_all(s_histWrap);
    lv_obj_set_width(s_histWrap, lv_pct(100));
    lv_obj_set_flex_grow(s_histWrap, 1);
    lv_obj_set_flex_flow(s_histWrap, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_bg_color(s_histWrap, lv_color_hex(0x10141a), 0);
    lv_obj_set_style_bg_opa(s_histWrap, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_histWrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_histWrap, LV_OBJ_FLAG_HIDDEN);

    s_histList = lv_obj_create(s_histWrap);
    lv_obj_remove_style_all(s_histList);
    lv_obj_set_width(s_histList, lv_pct(100));
    lv_obj_set_flex_grow(s_histList, 1);
    lv_obj_set_flex_flow(s_histList, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(s_histList, 4, 0);
    lv_obj_set_style_pad_ver(s_histList, 1, 0);
    lv_obj_set_style_pad_row(s_histList, 1, 0);
    lv_obj_add_event_cb(s_histList, [](lv_event_t*) { updateStickyDate(); updateSdWarn(); },
                        LV_EVENT_SCROLL, nullptr);

    s_histEarlier = lv_button_create(s_histList);
    lv_obj_remove_style_all(s_histEarlier);
    lv_obj_set_width(s_histEarlier, lv_pct(100));
    lv_obj_set_height(s_histEarlier, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_histEarlier, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(s_histEarlier, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_histEarlier, 4, 0);
    lv_obj_set_style_pad_ver(s_histEarlier, 9, 0);
    lv_obj_set_style_margin_ver(s_histEarlier, 2, 0);
    lv_obj_remove_flag(s_histEarlier, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(mkLabel(s_histEarlier, LV_SYMBOL_UP "  Load earlier messages", lv_color_hex(0xc0c8d0)));
    lv_obj_add_event_cb(s_histEarlier, [](lv_event_t*) {
        if (h_winLo == 0) return;
        h_winLo = h_winLo > PAGE_SIZE ? h_winLo - PAGE_SIZE : 0;
        if (h_winHi - h_winLo > MAXSPAN) h_winHi = h_winLo + MAXSPAN;
        renderHistory();
    }, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_histEarlier);

    s_histBubbles = lv_obj_create(s_histList);
    lv_obj_remove_style_all(s_histBubbles);
    lv_obj_set_width(s_histBubbles, lv_pct(100));
    lv_obj_set_height(s_histBubbles, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_histBubbles, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_histBubbles, 1, 0);
    lv_obj_remove_flag(s_histBubbles, LV_OBJ_FLAG_SCROLLABLE);

    s_histNewer = lv_button_create(s_histList);
    lv_obj_remove_style_all(s_histNewer);
    lv_obj_set_width(s_histNewer, lv_pct(100));
    lv_obj_set_height(s_histNewer, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_histNewer, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(s_histNewer, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_histNewer, 4, 0);
    lv_obj_set_style_pad_ver(s_histNewer, 9, 0);
    lv_obj_set_style_margin_ver(s_histNewer, 2, 0);
    lv_obj_remove_flag(s_histNewer, LV_OBJ_FLAG_SCROLLABLE);
    s_histNewerLbl = mkLabel(s_histNewer, LV_SYMBOL_DOWN "  Load newer messages", lv_color_hex(0xc0c8d0));
    lv_obj_center(s_histNewerLbl);
    lv_obj_add_event_cb(s_histNewer, [](lv_event_t*) {
        h_winHi += PAGE_SIZE;
        if (h_winHi > g_winLo) h_winHi = g_winLo;               /* never into the resident page */
        if (h_winHi - h_winLo > MAXSPAN) h_winLo = h_winHi - MAXSPAN;
        renderHistory();
    }, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_histNewer);

    /* Bottom bar: jump straight back to the newest (closes the overlay). */
    lv_obj_t* histBack = lv_button_create(s_histWrap);
    lv_obj_remove_style_all(histBack);
    lv_obj_set_width(histBack, lv_pct(100));
    lv_obj_set_height(histBack, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(histBack, lv_color_hex(0x2563a0), 0);
    lv_obj_set_style_bg_opa(histBack, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_ver(histBack, 8, 0);
    lv_obj_remove_flag(histBack, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(mkLabel(histBack, LV_SYMBOL_DOWN "  Back to latest", lv_color_white()));
    lv_obj_add_event_cb(histBack, [](lv_event_t*) { threadSnapNewest(); }, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), histBack);
}

/* Reflect the active identity's connection state onto the compose field. Until
 * the slot is ready (the post-reset window while rnsd connects), history is
 * readable but a send would be held — so disable the field and say why, rather
 * than take text that can't go out. Re-run whenever `ready` may have flipped. */
/* A group this account is no longer in takes no messages: the entry is shut
 * and its one line says why. "" while it still does. */
const char* groupEndedLine(const std::string& peer) {
    if (!peerIsGroup(peer)) return "";
    switch (groupState(peer)) {
        case GS_LEFT:    return "You left this group";
        case GS_REMOVED: return "You were removed from this group";
        case GS_DELETED: return "This group was deleted";
        default:         return "";
    }
}

void composeReflectUp() {
    if (!s_compose) return;
    const char* ended = groupEndedLine(g_curPeer);
    if (*ended) {
        lv_textarea_set_text(s_compose, "");
        lv_obj_add_state(s_compose, LV_STATE_DISABLED);
        lv_textarea_set_placeholder_text(s_compose, ended);
    } else if (g_id >= 0 && idReady(g_id)) {
        lv_obj_remove_state(s_compose, LV_STATE_DISABLED);
        lv_textarea_set_placeholder_text(s_compose, "LXMF Message");
    } else {
        lv_obj_add_state(s_compose, LV_STATE_DISABLED);
        lv_textarea_set_placeholder_text(s_compose, "Waiting for initialization…");
    }
}

void openThread(const std::string& peer) {
    closeInfo();                            /* e.g. a nomad-link open while the info page is up */
    rememberThreadPos();                    /* where the conv we're leaving was being read */
    if (!g_curPeer.empty() && g_curPeer != peer) saveDraft();   /* preserve the conv we're leaving */
    if (g_curPeer != peer) { dismissMsgActions(); cancelReply(); }   /* both belong to the conv being left */
    g_curPeer = peer;
    if (!s_thread) buildThreadShell();
    closeHistory();                         /* the overlay belongs to the conversation being left */
    lv_label_set_text(s_threadName, peerName(peer).c_str());
    updateThreadLink();
    updateThreadSignal();                   /* peer's direct signal, else the gateway signal */
    startIconSettle();                      /* land send + link icons (they rasterize off-task) */
    if (s_contacts) lv_obj_add_flag(s_contacts, LV_OBJ_FLAG_HIDDEN);
    if (s_idpick)   lv_obj_add_flag(s_idpick,   LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_thread, LV_OBJ_FLAG_HIDDEN);
    lcdProgramFullscreen(true);             /* immersive chat: no status bar */
    loadDraft(peer);                        /* restore this conversation's in-progress text */
    composeReflectUp();
    deferFocus(s_compose);                  /* focus always rests on the entry box */
    /* Paint the shell + "<loading conversation>" placeholder NOW; the heavy
     * record load + bubble build (seconds for a long thread) is deferred so the
     * screen never looks frozen. The window is built newest-first and the render
     * then lands on where this conversation was left this session — at its newest
     * if it was left there, or has not been opened. */
    g_needMsgLoad = true;
    auto left = g_leftAt.find(peer);
    g_anchorMid   = (left != g_leftAt.end()) ? left->second : "";
    g_scrollAfter = g_anchorMid.empty() ? 0 : 1;
    beginThreadLoad();
}

void onContactClick(lv_event_t* e) {
    openThread(*static_cast<std::string*>(lv_event_get_user_data(e)));
}

/* A typed address becomes a contact, and lxmf asks the mesh for a path. */
void addAndOpen(const std::string& peer) {
    if (g_id < 0) return;
    char k[48];
    snprintf(k, sizeof k, "lxmf.id.%d.cmd.contact_add", g_id);
    storageSet(k, peer.c_str());
    openThread(peer);
}

void onNewAddressClick(lv_event_t* e) {
    addAndOpen(*static_cast<std::string*>(lv_event_get_user_data(e)));
}

/* A contact tapped in the nomad browser (lxmf.url_lcd) waits here until an
 * identity is active — opened immediately for a single-identity box, or after
 * the user picks one (onIdPick) when the picker is up. */
void maybeOpenPending() {
    if (g_id < 0 || g_pendingOpenPeer.empty()) return;
    std::string p = g_pendingOpenPeer;
    g_pendingOpenPeer.clear();
    openThread(p);
}

/* The on-device nomad browser tapped an lxmf@<hash> link and wrote the dest
 * hash to lxmf.url_lcd. Runs on the lcd task (subscribed via lcdRun in
 * lxmfLcdRegister), so LVGL is safe here. The core lxmf task issues the path
 * request off the same key; this is UI only. */
void onLcdOpenUrl(const char* /*key*/, const char* val) {
    if (!val || !*val) return;                 /* a clear */
    std::string peer(val);
    size_t colon = peer.find(':');             /* "<hash>[:<nonce>]" */
    if (colon != std::string::npos) peer.erase(colon);
    if (peer.size() != 32) return;             /* 16-byte dest hash = 32 hex */
    for (char c : peer)
        if (!((c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F'))) return;
    for (auto& c : peer) if (c>='A'&&c<='Z') c = (char)(c - 'A' + 'a');

    g_pendingOpenPeer = peer;
    lcdShowProgram("LXMF");   /* build (first open) + raise; routes to picker if >1 id */
    maybeOpenPending();       /* single id: opens now; picker: waits for onIdPick */
}

/* ---- thread rendering ---- */

/* ---- Nomad page and RRC room links in message text ----
 * A message may quote a Nomad page URL "<32hex>:/path". We render those as
 * tappable links; a tap hands the URL to the Nomad browser via nomad.url_lcd
 * (nomad_lcd subscribes, brings itself forward, and navigates). This is the
 * exact reverse of nomad_lcd's lxmf@<hash> links → lxmf.url_lcd.
 * RRC links work the same way towards the RRC app: a tap writes rrc.url_lcd =
 * "<hub>[/<room>]|<nonce>" and the RRC app joins the room on that hub. */

/* Match a Nomad page link at line[pos]: 32 hex + ':' + '/' + a run of
 * non-space path chars, not part of a longer hex token. Fills `url` with
 * "<hash>:<path>" (hash lowercased); `len` is its byte length. */
bool matchNomadAt(const std::string& s, size_t pos, std::string& url, size_t& len) {
    auto hex = [](char c){ return (c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F'); };
    if (pos + 34 > s.size()) return false;                  /* 32 + ':' + '/' */
    for (int k = 0; k < 32; k++) if (!hex(s[pos + k])) return false;
    if (s[pos + 32] != ':' || s[pos + 33] != '/') return false;
    if (pos > 0 && hex(s[pos - 1])) return false;           /* inside a longer hex run */
    size_t e = pos + 33;                                    /* at the '/' */
    while (e < s.size() && !isspace((unsigned char)s[e])) e++;
    while (e > pos + 34 && strchr(".,;:!?)]}'\"", s[e - 1])) e--;   /* trailing punctuation */
    url.assign(s, pos, e - pos);
    for (int k = 0; k < 32; k++) if (url[k] >= 'A' && url[k] <= 'Z') url[k] = (char)(url[k] - 'A' + 'a');
    len = e - pos;
    return true;
}

/* Match an RRC link at s[pos], one of
 *   rrc://[#]<room>@<hub>      rrc://<hub>[:<dest>][/[#]<room>]
 *   rrc@<hub>                  #<room>@<hub>
 * Room = [A-Za-z0-9][A-Za-z0-9_.-]*, minus trailing '.'/'-'; hub/dest = 32 hex,
 * any case, and a hub written after '@' may be 64 hex, cut to its first 32. The
 * rrc forms must not follow a word character; the bare '#' form must start the
 * text or follow whitespace, '(' or ','. Nothing word-like may follow the link.
 * Fills `target` with "<hub>[/<room>]" (hub lowercased, room as typed); `len`
 * is the link's byte length. */
bool matchRrcAt(const std::string& s, size_t pos, std::string& target, size_t& len) {
    auto hex  = [](char c){ return (c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F'); };
    auto word = [](char c){ return isalnum((unsigned char)c) || c == '_'; };
    auto hex32 = [&](size_t q) {
        if (q + 32 > s.size()) return false;
        for (size_t k = 0; k < 32; k++) if (!hex(s[q + k])) return false;
        return true;
    };
    auto endsHere = [&](size_t e) { return e >= s.size() || !word(s[e]); };
    /* A room starting at q; returns its end (q when there is none). */
    auto roomEnd = [&](size_t q) {
        if (q >= s.size() || !isalnum((unsigned char)s[q])) return q;
        size_t e = q + 1;
        while (e < s.size() && (word(s[e]) || s[e] == '.' || s[e] == '-')) e++;
        return e;
    };
    /* "<room>@<hub>" from q (after any '#'): fills the outputs and returns true. */
    auto roomAtHub = [&](size_t q) {
        size_t r = roomEnd(q);
        if (r == q || r >= s.size() || s[r] != '@' || !hex32(r + 1)) return false;
        size_t e = r + 33;
        if (hex32(e)) e += 32;
        if (!endsHere(e)) return false;
        size_t rl = r;
        while (rl > q && (s[rl - 1] == '.' || s[rl - 1] == '-')) rl--;
        target = s.substr(r + 1, 32) + "/" + s.substr(q, rl - q);
        len = e - pos;
        return true;
    };
    char prev = pos > 0 ? s[pos - 1] : ' ';
    bool ok = false;
    if (s.compare(pos, 4, "rrc@") == 0) {
        if (word(prev) || !hex32(pos + 4)) return false;
        size_t e = pos + 36;
        if (hex32(e)) e += 32;
        if (!endsHere(e)) return false;
        target = s.substr(pos + 4, 32);
        len = e - pos;
        ok = true;
    } else if (s.compare(pos, 6, "rrc://") == 0) {
        if (word(prev)) return false;
        size_t p = pos + 6;
        ok = roomAtHub(s[p] == '#' ? p + 1 : p);
        if (!ok && hex32(p)) {
            size_t e = p + 32;
            target = s.substr(p, 32);
            if (e < s.size() && s[e] == ':' && hex32(e + 1)) e += 33;
            if (e < s.size() && s[e] == '/') {
                size_t q = e + 1;
                if (q < s.size() && s[q] == '#') q++;
                size_t r = roomEnd(q);
                while (r > q && (s[r - 1] == '.' || s[r - 1] == '-')) r--;
                if (r > q) { target += "/" + s.substr(q, r - q); e = r; }
            }
            if (endsHere(e)) { len = e - pos; ok = true; }
        }
    } else if (s[pos] == '#') {
        if (!(isspace((unsigned char)prev) || prev == '(' || prev == ',')) return false;
        ok = roomAtHub(pos + 1);
    }
    if (ok) for (size_t k = 0; k < 32; k++) target[k] = (char)tolower((unsigned char)target[k]);
    return ok;
}

void onLinkClick(lv_event_t* e) {
    size_t idx = (size_t)(intptr_t)lv_event_get_user_data(e);
    if (idx >= g_linkTargets.size()) return;
    /* "<value>|<nonce>" — nonce makes repeat taps re-fire (the reader strips
     * it). Values fit comfortably; guard the buffer regardless. */
    char v[160];
    snprintf(v, sizeof v, "%s|%u", g_linkTargets[idx].value.c_str(), (unsigned)millis());
    storageSet(g_linkTargets[idx].key, v);
}

/* Render a message body into the bubble. No link → one wrapping label. With
 * link(s) → the body is split at link boundaries into plain labels and
 * clickable blue link labels, each wrapping within the bubble; they stack in
 * the bubble's column. (A label can't make a substring clickable, so a link
 * becomes its own widget — the same constraint nomad_lcd handles for lxmf@
 * links.) */
/* Returns the last plain text label when the message has no links (so the
 * inline-timestamp path can measure its last line); nullptr when it also holds
 * link widgets. */
lv_obj_t* addBubbleText(lv_obj_t* bub, const std::string& content) {
    std::string body = printable(content, false);   /* drop unrenderables, keep newlines */

    /* One label per line — a CR ends a label. A long body would otherwise be a
     * single mega-label that LVGL re-wraps in full on every reflow; splitting it
     * keeps each label's layout cheap. Returns the last label made in [from,to). */
    auto addText = [&](size_t from, size_t to) -> lv_obj_t* {
        if (to <= from) return nullptr;              /* empty run (e.g. leading/adjacent link) */
        lv_obj_t* last = nullptr;
        size_t s = from;
        while (s <= to) {
            size_t nl = body.find('\n', s);
            size_t e = (nl == std::string::npos || nl > to) ? to : nl;
            lv_obj_t* l = mkLabel(bub, body.substr(s, e - s), lv_color_white());
            lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_max_width(l, 228, 0);
            last = l;
            if (e == to) break;
            s = e + 1;                               /* past the CR */
        }
        return last;
    };

    size_t i = 0, textStart = 0;
    bool any = false;
    while (i < body.size()) {
        std::string url; size_t len;
        const char* key = matchNomadAt(body, i, url, len) ? "nomad.url_lcd"
                        : matchRrcAt(body, i, url, len)   ? "rrc.url_lcd" : nullptr;
        if (key) {
            addText(textStart, i);
            lv_obj_t* l = mkLabel(bub, body.substr(i, len), lv_color_hex(0x6db3ff));
            lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_max_width(l, 228, 0);
            lv_obj_set_style_text_decor(l, LV_TEXT_DECOR_UNDERLINE, 0);
            lv_obj_add_flag(l, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(l, 4);
            size_t idx = g_linkTargets.size();
            g_linkTargets.push_back({key, url});
            lv_obj_add_event_cb(l, onLinkClick, LV_EVENT_CLICKED, (void*)(intptr_t)idx);
            if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), l);
            i += len;
            textStart = i;
            any = true;
        } else {
            i++;
        }
    }
    if (!any) return addText(0, body.size());        /* single plain label */
    addText(textStart, body.size());
    return nullptr;                                   /* has links → not a single label */
}

/* Fill a bubble's meta row: the ALL-CAPS status name (outbound only, left, in
 * smaller print) at one end; the timestamp + delivery glyph at the other. Rebuilt
 * whole on a status/tries change — three small labels, and only on an actual
 * transition. Glyph: DELIVERED ✓✓ green · CANCELLED ✕ grey · gave-up
 * (tries == 255) ✕ red · else … in flight. Inbound shows only the timestamp. */
/* Fold a LoRa hop's RSSI (dBm) + SNR (dB) into 1..4 bars; 0 = no signal data.
 * Mirrors the web UI's loraBars(): each dimension normalised 0..1 against
 * LoRa-relevant endpoints, link scores as its WORSE dimension. LoRa demodulates
 * below the noise floor, hence the negative SNR floor. Endpoints are field-tunable. */
int loraBars(bool haveRssi, double rssi, bool haveSnr, double snr) {
    if (!haveRssi && !haveSnr) return 0;
    auto clamp01 = [](double x) { return x < 0 ? 0.0 : (x > 1 ? 1.0 : x); };
    double q = 1.0;
    if (haveRssi) q = std::min(q, clamp01((rssi + 120) / 60));   // -120 … -60 dBm
    if (haveSnr)  q = std::min(q, clamp01((snr  +  15) / 25));   //  -15 … +10 dB
    return 1 + (int)(q * 3.999);                                 // 1..4
}

/* Build a row of 4 ascending amber link-quality bars into `parent` (caller
 * parents/positions it). All bars start dim; recolour with setSignalBars(). */
/* An amber link-quality bars widget: give it a parent (and it inherits the bar
 * heights below); it sizes its own WIDTH from how many bars setSignalBars puts
 * in it. Returns an empty content-width flex row — the bars themselves are
 * (re)built by setSignalBars so the same box switches between one and two sets. */
lv_obj_t* makeSignalBars(lv_obj_t* parent) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(box, lcdPx(1), 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

/* (Re)build the bars in `box`. `local` (1..4) renders as an ascending set
 * (2,4,6,8 px). When `remote` >= 0 a mirrored DESCENDING set (8,6,4,2 px) is
 * drawn first, so a link with both readings shows as a valley — remote
 * down-staircase, then local up. Lit amber = strength, dim amber = unlit.
 * local<=0 && remote<0 hides the whole widget. */
void setSignalBars(lv_obj_t* box, int local, int remote /* = -1 */, int heightPct /* = 100 */) {
    if (!box) return;
    lv_obj_clean(box);
    if (local <= 0 && remote < 0) { lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN); return; }
    auto addBar = [&](int steps, bool lit) {
        lv_obj_t* b = lv_obj_create(box);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, lcdPx(2), lcdPx(steps * heightPct / 100));
        lv_obj_set_style_radius(b, lcdPx(1), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, lit ? lv_color_hex(0xffd400) : lv_color_hex(0x4a441c), 0);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    };
    if (remote >= 0)                                       /* remote: descending 8,6,4,2 */
        for (int j = 0; j < 4; j++) addBar(8 - 2 * j, j < remote);
    for (int i = 0; i < 4; i++) addBar(2 + 2 * i, i < local);   /* local: ascending 2,4,6,8 */
    lv_obj_remove_flag(box, LV_OBJ_FLAG_HIDDEN);
}

/* Bars for the gateway signal record rnsd.gw.{rssi,snr} (dBm / dB as text), 0
 * when neither field is present. */
int signalBarsAt(const std::string& prefix) {
    std::string r = storageGetStr((prefix + ".rssi").c_str(), "");
    std::string s = storageGetStr((prefix + ".snr").c_str(),  "");
    if (r.empty() && s.empty()) return 0;
    return loraBars(!r.empty(), atof(r.c_str()), !s.empty(), atof(s.c_str()));
}

/* The radio's own record of a peer, from SUPE's per-peer publication
 * `lora.<n>.meas.<slot>.*` (iface-lora README): the slot whose `tags` holds the
 * first six hex characters of the peer's destination hash. Returns the record's
 * key prefix, or "" when no radio has measured this peer. The publication is
 * republished every 15 s and the contact list asks once per row, so the
 * tag→slot index is walked at most once per second and cached between. */
struct MeasIdx { std::string base, tags; };
static std::vector<MeasIdx> s_measIdx;
static uint32_t s_measIdxMs = 0;
static void measIdxLeaf(const char* key, const char* val) {
    const char* d = strrchr(key, '.');
    if (!d || strcmp(d + 1, "tags") != 0) return;
    s_measIdx.push_back({ std::string(key, d - key), val ? val : "" });
}
std::string peerMeasBase(const std::string& peer) {
    if (peer.size() < 6) return "";
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (s_measIdx.empty() || now - s_measIdxMs > 1000) {
        s_measIdx.clear();
        for (int n = 0; n < 4; n++) {
            char pre[24];
            snprintf(pre, sizeof pre, "lora.%d.meas", n);
            storageForEach(pre, measIdxLeaf);
        }
        s_measIdxMs = now;
    }
    std::string tag = peer.substr(0, 6);
    for (auto& e : s_measIdx)
        if (e.tags.find(tag) != std::string::npos) return e.base;
    return "";
}

/* Bars for a peer from the radio's measurement of it (rssi dBm, snr dB×10), 0
 * when no radio has heard it. */
int peerSignalBars(const std::string& peer) {
    std::string base = peerMeasBase(peer);
    if (base.empty()) return 0;
    std::string r = storageGetStr((base + ".rssi").c_str(), "");
    std::string s = storageGetStr((base + ".snr").c_str(),  "");
    if (r.empty() && s.empty()) return 0;
    return loraBars(!r.empty(), atof(r.c_str()), !s.empty(), atof(s.c_str()) / 10.0);
}

/* Age-fade for the gateway bars: full opacity fresh, linearly to 0 over 30 min
 * from rnsd.gw.timestamp (unix s, device clock — same domain as time()). 255 =
 * opaque; 0 = fully faded (caller hides). No timestamp / no clock ⇒ no fade. */
int gwOpa() {
    int ts = storageGetInt("rnsd.gw.timestamp", 0);
    if (ts <= 0) return 255;
    time_t now = time(nullptr);
    if (now <= 0) return 255;
    long age = (long)now - ts;
    const long FADE_S = 30 * 60;
    if (age <= 0)      return 255;
    if (age >= FADE_S) return 0;
    return (int)(255 - (age * 255 / FADE_S));
}

/* System status-bar bars: the gateway/infrastructure signal (rnsd.gw.*) — the
 * received quality of the transport node that last relayed a packet to us,
 * faded by age. s_gwBars lives in the shell status bar (created once in
 * appInit), so it persists across app opens; a null handle (status bar not up)
 * no-ops. */
void gwSignalUpdate(const char* = nullptr, const char* = nullptr) {
    int bars = signalBarsAt("rnsd.gw");
    int opa  = gwOpa();
    if (bars <= 0 || opa <= 0) { setSignalBars(s_gwBars, 0); return; }
    setSignalBars(s_gwBars, bars, -1, /*heightPct=*/150);   /* taller in the status line */
    if (s_gwBars) lv_obj_set_style_opa(s_gwBars, (lv_opa_t)opa, 0);
}

/* Conversation-header bars: the radio's own measurement of the open peer
 * (SUPE's lora.<n>.meas.*), which OVERRULES the gateway signal; when no radio
 * has heard them, fall back to the (age-faded) gateway signal. The peer's own
 * record never fades — the radio drops it when the peer is gone. */
void updateThreadSignal() {
    if (!s_threadSig) return;
    int bars = 0, opa = 255;
    if (!g_curPeer.empty()) {
        bars = peerSignalBars(g_curPeer);
        if (bars <= 0) { bars = signalBarsAt("rnsd.gw"); opa = gwOpa(); }
    }
    if (bars <= 0 || opa <= 0) { setSignalBars(s_threadSig, 0); return; }
    setSignalBars(s_threadSig, bars);
    lv_obj_set_style_opa(s_threadSig, (lv_opa_t)opa, 0);
}

/* The gw record or a radio's peer measurements changed: refresh the status-bar
 * bars and the open thread's header, and (for a measurement) mark the contact
 * list dirty so its per-row bars redraw. Registered on the lcd task so it may
 * touch LVGL. */
void onSignalChange(const char* key, const char*) {
    gwSignalUpdate();
    updateThreadSignal();
    if (s_layer && key && strncmp(key, "lora.", 5) == 0) {
        g_listDirty = true;
        scheduleRefresh();
    }
}

/* ---- proxy glyph: a small dotted right-arrow (mail going somewhere else) ---- */

/* Recolour every part of an arrow built by makeProxyArrow. Setting both bg and
 * line colour on each child is harmless — the dashes render bg only, the
 * chevron line only. */
void tintProxyArrow(lv_obj_t* box, lv_color_t c) {
    if (!box) return;
    uint32_t n = lv_obj_get_child_count(box);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* ch = lv_obj_get_child(box, (int32_t)i);
        lv_obj_set_style_bg_color(ch, c, 0);
        lv_obj_set_style_line_color(ch, c, 0);
    }
}

/* Build the glyph into `parent` (caller positions it): three square dashes as
 * the shaft + an lv_line chevron as the head, vertically centred in a
 * content-sized flex row. ~13×6 px at zoom 1. Recolour with tintProxyArrow(). */
lv_obj_t* makeProxyArrow(lv_obj_t* parent, lv_color_t color) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(box, lcdPx(2), 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < 3; i++) {                     /* the dashed shaft */
        lv_obj_t* d = lv_obj_create(box);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, lcdPx(2), lcdPx(2));
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_remove_flag(d, LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_t* head = lv_line_create(box);             /* the chevron head */
    auto* pts = new lv_point_precise_t[3];
    lv_value_precise_t w = (lv_value_precise_t)lcdPx(3);
    lv_value_precise_t h = (lv_value_precise_t)lcdPx(6);
    pts[0] = { 0, 0 };
    pts[1] = { w, (lv_value_precise_t)(h / 2) };
    pts[2] = { 0, h };
    lv_line_set_points(head, pts, 3);
    lv_obj_set_style_line_width(head, lcdPx(2), 0);
    lv_obj_set_style_line_rounded(head, true, 0);
    /* A content-sized line widget is only as wide as its max point x, but the
     * rounded stroke overhangs the tip by ~half its width — size it explicitly
     * so the point of the arrow isn't clipped. */
    lv_obj_set_size(head, w + lcdPx(2), h + lcdPx(2));
    lv_obj_add_event_cb(head, [](lv_event_t* e) {     /* the line keeps the points by pointer */
        delete[] static_cast<lv_point_precise_t*>(lv_event_get_user_data(e));
    }, LV_EVENT_DELETE, pts);
    tintProxyArrow(box, color);
    return box;
}

/* Signal-style delivery ticks: one open circle (reached a mailbox) or two
 * overlapping open circles (delivered), each with its own check, with the front
 * circle occluding the back one in the bubble background — so the thin
 * bubble-coloured seam reads between the two. The shapes carry the same
 * geometry as the web's DeliveryTicks component on a thinner stroke, and ship
 * as /fixed/icons/tick-<variant>.svg so nanosvg anti-aliases them at exactly
 * the size they are drawn. `base` is a string literal: it is kept in the
 * widget's user_data for the re-source pass, so it must outlive the widget. */
static lv_obj_t* makeDeliveryTicks(lv_obj_t* parent, const char* base)
{
    lv_obj_t* img = lv_image_create(parent);
    lv_obj_set_size(img, tickIconPx(), tickIconPx());
    lv_obj_set_user_data(img, (void*)base);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_SCROLLABLE);
    applyTickIcon(img);
    return img;
}

/* System status-bar proxy indicator: the selected identity's Channel to the
 * server holding its account (lxmf.id.<n>.proxy_link). Key absent/"" = this
 * device answers on its own address → hidden; "down" grey, "connecting"
 * amber, "active" green. That is the whole state a proxied user needs at a
 * glance: while it is not green, mail is arriving at the server and not here.
 * Before the messenger has picked a slot (g_id < 0) it follows the lowest
 * loaded identity. s_proxyInd lives in the shell status bar (created once in
 * appInit), so it persists across app opens; a null handle (status bar not up)
 * no-ops. */
void proxyStatusUpdate(const char*, const char*) {
    if (!s_proxyInd) return;
    int n = g_id;
    if (n < 0) {
        std::vector<int> ids;
        loadedIds(ids);
        if (!ids.empty()) n = ids[0];
    }
    std::string st;
    if (n >= 0) {
        char k[48];
        snprintf(k, sizeof k, "lxmf.id.%d.proxy_link", n);
        st = storageGetStr(k, "");
    }
    if (st.empty()) { lv_obj_add_flag(s_proxyInd, LV_OBJ_FLAG_HIDDEN); return; }
    uint32_t c = st == "active"     ? 0x3fa34du :
                 st == "connecting" ? 0xd4a017u : 0x888888u;
    tintProxyArrow(s_proxyInd, lv_color_hex(c));
    lv_obj_remove_flag(s_proxyInd, LV_OBJ_FLAG_HIDDEN);
}

/* Make an object and its whole subtree transparent to touch, so a press falls
 * through to the clickable ancestor beneath it. A plain lv_obj is CLICKABLE by
 * default; the meta row's grow-spacer and signal-bar boxes would otherwise win
 * the hit-test over the bubble and swallow the long-press that opens the
 * message detail — leaving only the (non-clickable) text labels pressable.
 * Links live in the bubble body, never in meta, so this strips no real tap
 * target. */
void passThroughInput(lv_obj_t* o) {
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++)
        passThroughInput(lv_obj_get_child(o, (int32_t)i));
}

void fillMeta(lv_obj_t* meta, const Msg& m) {
    lv_obj_clean(meta);

    /* Status name (outbound, tiny) on the LEFT — SUPPRESSED for DELIVERED (the ✓✓
     * says it), single line so a long name never stacks (DE-LIV-ER-ED). */
    bool showStatus = !m.in && m.status != LXMF_ST_DELIVERED;
    if (showStatus) {
        lv_obj_t* st = lv_label_create(meta);
        lv_obj_set_style_text_font(st, kFontTiny, 0);
        lv_obj_set_style_text_color(st, lv_color_hex(0x8a93a0), 0);
        lv_label_set_long_mode(st, LV_LABEL_LONG_CLIP);
        lv_label_set_text(st, lxmfStatusName(m.status));
    }

    /* Grow-spacer that pushes the time + glyph to the RIGHT — after the status when
     * there is one (a 22px min-gap that also sizes short bubbles), or LEADING when
     * there isn't (inbound / delivered), so the time is right-aligned there too. */
    lv_obj_t* sp = lv_obj_create(meta);
    lv_obj_remove_style_all(sp);
    lv_obj_set_size(sp, showStatus ? 22 : 1, 1);
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE);

    char tbuf[64] = "";
    if (m.ts > 0) {
        time_t tt = m.ts;
        struct tm tmv {};
        localtime_r(&tt, &tmv);
        /* Per-message time format is a user setting honoured here + in the web UI. */
        std::string fmt = storageGetStr("s.lxmf.msg_time_format", "%H:%M");
        strftime(tbuf, sizeof tbuf, fmt.c_str(), &tmv);
    }
    if (sdTimed(m)) {
        lv_obj_t* ti = makeDeliveryTicks(meta, sdIconName(sdStep(m.self_destruct, m.opened_ts,
                                                                 (long)time(nullptr))));
        lv_obj_set_style_image_recolor(ti, lv_color_hex(0xc0c8d0), 0);
        lv_obj_set_style_image_recolor_opa(ti, LV_OPA_COVER, 0);
    }

    lv_obj_t* tl = lv_label_create(meta);        /* time (right, small) */
    lv_obj_set_style_text_font(tl, kFontSmall, 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(0xc0c8d0), 0);
    lv_label_set_text(tl, tbuf);

    if (!m.in) {
        /* Signal-style ticks: two open circles = delivered, one = a machine
         * that is not mine has it (a proxy server, or a propagation node
         * awaiting pickup). A real failure or refusal is ✕; cancelled a grey ✕;
         * else in flight. */
        if (m.status == LXMF_ST_DELIVERED ||
            m.status == LXMF_ST_OUR_PROXY_DELIVERED) {
            makeDeliveryTicks(meta, "tick-delivered");
        } else if (m.status == LXMF_ST_ON_OUR_PROXY || m.status == LXMF_ST_ON_PN) {
            makeDeliveryTicks(meta, "tick-sent");
        } else {
            const char* sym = "...";                 /* in flight */
            lv_color_t  col = lv_color_hex(0x8a93a0);
            if (m.status == LXMF_ST_CANCELLED)     { sym = LV_SYMBOL_CLOSE; }
            else if (m.tries == LXMF_TRIES_GAVEUP) { sym = LV_SYMBOL_CLOSE; col = lv_color_hex(0xd9534f); }
            lv_obj_t* ic = lv_label_create(meta);
            lv_obj_set_style_text_font(ic, kFontSmall, 0);
            lv_obj_set_style_text_color(ic, col, 0);
            lv_label_set_text(ic, sym);
        }
    }

    /* The whole meta row must let the bubble's long-press through. */
    passThroughInput(meta);
}

/* Pin the time to the bubble's right at ALL widths: measure the meta line's
 * natural width, reserve it as the bubble's min-width, then let the meta fill the
 * bubble so its grow-spacer spreads status-left / time-right. Called after every
 * fillMeta (bubble grows/shrinks as the status name changes). */
void fitBubbleMeta(lv_obj_t* meta) {
    if (!meta) return;
    lv_obj_t* bub = lv_obj_get_parent(meta);
    if (!bub) return;
    lv_obj_set_width(meta, LV_SIZE_CONTENT);     /* measure the natural line width */
    lv_obj_update_layout(meta);
    int32_t mw = lv_obj_get_width(meta) + 12;    /* + the bubble's horizontal padding */
    lv_obj_set_style_min_width(bub, mw > 60 ? mw : 60, 0);
    lv_obj_set_width(meta, lv_pct(100));         /* fill the bubble → spacer spreads → time right */
}

/* WhatsApp-style inline meta: if the message's last line ends with room for the
 * meta to its right — within the max bubble width — pin the meta to the bubble's
 * RIGHT on that line, nudged 3px lower. The bubble widens just enough to clear the
 * text by GAP; a single-line message grows toward max width to make room; if it
 * still won't fit, we bail and the caller drops the meta to its own line.
 * Returns true when inlined. `textLabel` is the message's LAST text label. */
bool tryInlineMeta(lv_obj_t* bub, lv_obj_t* textLabel, lv_obj_t* meta) {
    if (!bub || !textLabel || !meta) return false;
    lv_obj_set_width(meta, LV_SIZE_CONTENT);
    lv_obj_update_layout(bub);
    int32_t metaW = lv_obj_get_width(meta);
    int32_t lineH = lv_font_get_line_height(kFont);

    const char* lt = lv_label_get_text(textLabel);
    lv_point_t pos;
    /* char_id past the end clamps to the text end → position after the last glyph.
     * A byte count is >= the UTF-8 letter count, so it always lands there. pos is in
     * the LABEL's own space; add the label's offset within the bubble content so a
     * CR-split body tucks onto its last label's last line, not the first. */
    lv_label_get_letter_pos(textLabel, (uint32_t)strlen(lt), &pos);
    lv_area_t la, ba;
    lv_obj_get_coords(textLabel, &la);
    lv_obj_get_content_coords(bub, &ba);
    int32_t labelTop = la.y1 - ba.y1;

    int32_t metaH = lv_obj_get_height(meta);
    const int32_t GAP = 12;   /* min horizontal space between the text and the meta */
    if (pos.x + GAP + metaW > 228) return false;       /* won't fit even at max width */

    lv_obj_add_flag(meta, LV_OBJ_FLAG_FLOATING);       /* out of the column flow */
    lv_obj_set_style_margin_top(meta, 0, 0);
    /* Widen just enough that the meta clears the last line's text by GAP — a wider
     * line elsewhere keeps its width (this min is only a floor). */
    int32_t need = pos.x + GAP + metaW + 12;           /* + bubble pad_hor */
    lv_obj_set_style_min_width(bub, need > 60 ? need : 60, 0);
    /* Pin to the bubble's RIGHT (not just after the last word). The meta font is
     * smaller than the text, so sit it at the last line's BOTTOM, then nudge 3px
     * lower — the balloon grows by exactly that 3px spill. */
    int32_t off = lcdPx(3);
    int32_t y = labelTop + pos.y + (lineH - metaH) + off;
    lv_obj_set_style_pad_bottom(bub, off, 0);
    lv_obj_align(meta, LV_ALIGN_TOP_RIGHT, 0, y);
    return true;
}

/* Place the meta after a (re)fill: tuck it onto the message's last line when it
 * fits (single text label only), else pin it right on its own line. Applies to
 * every message — sent, delivered, inbound. Resets prior inline/own-line state
 * first so a status transition re-lays-out cleanly both ways. */
void layoutMeta(lv_obj_t* bub, lv_obj_t* meta, uint8_t /*status*/) {
    if (!bub || !meta) return;
    lv_obj_remove_flag(meta, LV_OBJ_FLAG_FLOATING);                        /* back into the column */
    lv_obj_set_style_margin_top(meta, lv_font_get_line_height(kFont) / 3, 0);
    lv_obj_set_style_pad_bottom(bub, 0, 0);                                /* undo any ⅓-line growth */
    lv_obj_set_style_min_width(bub, 60, 0);
    /* Inline onto the last text label (the child just before meta) — but only when
     * no child is a link widget, so a floated meta never covers a tappable link. */
    lv_obj_t* textLabel = nullptr;
    uint32_t n = lv_obj_get_child_count(bub);
    if (n >= 2) {
        bool hasLink = false;
        for (uint32_t i = 0; i + 1 < n; i++)
            if (lv_obj_has_flag(lv_obj_get_child(bub, i), LV_OBJ_FLAG_CLICKABLE)) { hasLink = true; break; }
        if (!hasLink) textLabel = lv_obj_get_child(bub, n - 2);
    }
    if (textLabel && textLabel != meta && tryInlineMeta(bub, textLabel, meta))
        return;
    fitBubbleMeta(meta);
}

/* ---- replies: quote blocks, the message-actions popup, text selection ----
 *
 * A long press on a bubble opens three icons over it — reply, details, delete —
 * and a press that lands on the message's text selects the word under it first,
 * which a drag then grows. Reply takes whatever is selected: nothing selected
 * quotes the message as a whole (`reply_to` alone on the wire), a fragment
 * quotes that fragment (`reply_quote` beside it). The quote then sits above the
 * typing area until the message goes, and in the balloon afterwards, at both
 * ends.
 *
 * What a quote block SHOWS is read out of this device's own copy of the quoted
 * message: a fragment that arrived on the wire is drawn only where it really
 * occurs there. So a quote cannot say something its message does not, and a
 * reply to a message this device never saw says only that it is one. The one
 * exception is a fragment that names no message — a group passes a quote on
 * without its reply_to once it no longer knows the copy it names — which is
 * drawn as it came, under no author. */

lv_obj_t*   s_msgActs  = nullptr;       /* the three-icon popup, floating over the thread */
std::string g_actsKey;                  /* the message it acts on */
lv_obj_t*   s_msgConfirm = nullptr;     /* delete-this-message confirmation */
std::string g_delKey;

/* A live selection: the label carrying it, the letter the drag started from, and
 * the text it currently covers. The thread's scrolling is off while one is up,
 * so dragging grows the selection instead of scrolling away from it. */
lv_obj_t*   g_selLabel  = nullptr;
uint32_t    g_selAnchor = 0;
std::string g_selText;

/* The bubble briefly marked after following a quote back to it, and the timer
 * that takes the mark off again. */
lv_obj_t*   g_flashObj   = nullptr;
lv_timer_t* g_flashTimer = nullptr;

/* Byte offset of letter `n` (the string's end past the last letter). The label's
 * selection counts letters; a fragment is bytes. */
size_t utf8ByteOf(const std::string& s, uint32_t n) {
    size_t i = 0;
    for (uint32_t seen = 0; seen < n && i < s.size(); seen++) {
        i++;
        while (i < s.size() && (((uint8_t)s[i]) & 0xC0) == 0x80) i++;
    }
    return i;
}

/* Letters before byte offset `b` — the inverse of utf8ByteOf. */
uint32_t utf8LettersTo(const std::string& s, size_t b) {
    uint32_t n = 0;
    for (size_t i = 0; i < b && i < s.size(); i++)
        if ((((uint8_t)s[i]) & 0xC0) != 0x80) n++;
    return n;
}

/* One line of quotable text: unrenderables dropped, whitespace collapsed,
 * clipped with an ellipsis. */
std::string quoteLine(const std::string& text, size_t max = 60) {
    std::string one;
    bool sp = false;
    for (char c : printable(text, true)) {
        bool ws = (c == ' ' || c == '\t' || c == '\n' || c == '\r');
        if (ws) { sp = !one.empty(); continue; }
        if (sp) { one += ' '; sp = false; }
        one += c;
    }
    if (one.size() <= max) return one;
    size_t cut = max;                      /* never cut a UTF-8 sequence in half */
    while (cut > 0 && (((uint8_t)one[cut]) & 0xC0) == 0x80) cut--;
    return one.substr(0, cut) + "...";
}

const Msg* msgByKey(const std::string& key) {
    for (auto& m : g_msgs) if (m.peer == g_curPeer && m.key == key) return &m;
    return nullptr;
}
const Msg* msgByMid(const std::string& mid) {
    if (mid.empty()) return nullptr;
    for (auto& m : g_msgs) if (m.peer == g_curPeer && m.message_id == mid) return &m;
    return nullptr;
}

/* The message `m` replies to, if this device holds it. A reply that carries a
 * quote and no reply_to is one a group passed on after it had lost track of
 * the message quoted. */
bool isReply(const Msg& m) { return hexSet(m.reply_to) || !m.reply_quote.empty(); }
const Msg* replyTarget(const Msg& m) {
    return hexSet(m.reply_to) ? msgByMid(m.reply_to) : nullptr;
}

/* The text a message shows: a group copy without the sender prefix. */
std::string shownText(const Msg& m) {
    if (!fromGroupMember(m)) return m.content;
    std::string body;
    splitGroupPrefix(m.content, body);
    return body;
}

/* Who wrote a message, as a quote or reply strip names them. */
std::string authorOf(const Msg& m) {
    if (!m.in) return "You";
    if (fromGroupMember(m)) {
        std::string body;
        return groupSenderName(m, splitGroupPrefix(m.content, body));
    }
    return peerName(m.peer);
}

/* What a bubble's quote block says. `have` is "this message is a reply"; a `key`
 * means the quoted message is here, and `text` the line to draw. */
struct QuoteView { std::string key, who, text; bool have = false; };

QuoteView quoteFor(const Msg& m) {
    QuoteView q;
    if (!isReply(m)) return q;
    q.have = true;
    /* Nothing named to check the quote against: it is drawn as it came. */
    if (!hexSet(m.reply_to)) { q.text = quoteLine(m.reply_quote); return q; }
    const Msg* t = replyTarget(m);
    if (!t) return q;
    q.key  = t->key;
    q.who  = authorOf(*t);
    q.text = quoteLine(!m.reply_quote.empty() &&
                       t->content.find(m.reply_quote) != std::string::npos
                           ? m.reply_quote : shownText(*t));
    return q;
}

void flashTimerCb(lv_timer_t*) {
    if (g_flashObj && lv_obj_is_valid(g_flashObj))
        lv_obj_set_style_outline_width(g_flashObj, 0, 0);
    g_flashObj = nullptr;
    g_flashTimer = nullptr;
}

/* Mark a bubble just scrolled to, briefly — long enough to find it by eye. */
void flashBubble(lv_obj_t* row) {
    if (!row) return;
    lv_obj_t* bub = lv_obj_get_child(row, -1);     /* last: a timer notice may lead the row */
    if (!bub) return;
    if (g_flashTimer) { lv_timer_delete(g_flashTimer); flashTimerCb(nullptr); }
    g_flashObj = bub;
    lv_obj_set_style_outline_color(bub, lv_color_hex(0x78aa8c), 0);
    lv_obj_set_style_outline_width(bub, lcdPx(2), 0);
    lv_obj_set_style_outline_opa(bub, LV_OPA_COVER, 0);
    g_flashTimer = lv_timer_create(flashTimerCb, 1600, nullptr);
    lv_timer_set_repeat_count(g_flashTimer, 1);
}

/* Follow a quote back to the message it came from. On this page that is a
 * scroll; older than this page it is the history overlay, opened on it. */
void jumpToKey(const std::string& key) {
    const Msg* t = msgByKey(key);
    if (!t) return;
    size_t ix = 0; bool found = false;
    for (auto& m : g_msgs) {
        if (m.peer != g_curPeer) continue;
        if (&m == t) { found = true; break; }
        ix++;
    }
    if (!found) return;
    /* On the page being read: close the history overlay if it is what is up, and
     * scroll to it. Older than that page: the overlay, opened on it. */
    lv_obj_t* row = (ix >= g_winLo && ix < g_winHi) ? bubbleRow(g_bubbles, t->key) : nullptr;
    if (row) {
        closeHistory();
        lv_obj_update_layout(s_msgList);
        lv_obj_scroll_to_y(s_msgList, lv_obj_get_y(s_bubbles) + lv_obj_get_y(row), LV_ANIM_ON);
        flashBubble(row);
        updateThreadDownVis();
        return;
    }
    openHistoryAt(ix, t->key);
    flashBubble(bubbleRow(g_histRefs, t->key));
}

/* ---- text selection inside a bubble ---- */

/* Give a label the selection colours (once — they are style-only): white on a
 * blue brighter than the outbound balloon's own, so a selection reads the same
 * way in either direction's bubble. */
void selStyle(lv_obj_t* l) {
    lv_obj_set_style_bg_color(l, lv_color_hex(0x2f7fdd), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_text_color(l, lv_color_white(), LV_PART_SELECTED);
}

void clearSelection() {
    if (g_selLabel && lv_obj_is_valid(g_selLabel)) {
        lv_label_set_text_selection_start(g_selLabel, LV_DRAW_LABEL_NO_TXT_SEL);
        lv_label_set_text_selection_end(g_selLabel, LV_DRAW_LABEL_NO_TXT_SEL);
    }
    g_selLabel = nullptr;
    g_selText.clear();
    if (s_msgList) lv_obj_add_flag(s_msgList, LV_OBJ_FLAG_SCROLLABLE);
}

/* The text label of `bub` under a screen point — the message's own lines only,
 * so the meta row and a withheld body's download offer are not selectable. */
lv_obj_t* labelAt(lv_obj_t* bub, const lv_point_t& p) {
    uint32_t n = lv_obj_get_child_count(bub);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* c = lv_obj_get_child(bub, (int32_t)i);
        if (!lv_obj_check_type(c, &lv_label_class)) continue;
        if (lv_obj_has_flag(c, LV_OBJ_FLAG_CLICKABLE)) continue;   /* a link, or the download offer */
        lv_area_t a; lv_obj_get_coords(c, &a);
        if (p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2) return c;
    }
    return nullptr;
}

/* Set the selection between the anchor and letter `to`, and remember the text. */
void selApply(uint32_t to) {
    if (!g_selLabel || !lv_obj_is_valid(g_selLabel)) return;
    uint32_t a = g_selAnchor < to ? g_selAnchor : to;
    uint32_t b = g_selAnchor < to ? to : g_selAnchor;
    lv_label_set_text_selection_start(g_selLabel, a);
    lv_label_set_text_selection_end(g_selLabel, b);
    const char* txt = lv_label_get_text(g_selLabel);
    std::string s = txt ? txt : "";
    size_t from = utf8ByteOf(s, a), to_b = utf8ByteOf(s, b);
    g_selText = s.substr(from, to_b - from);
}

/* The letter of `l` under a screen point. */
uint32_t letterAt(lv_obj_t* l, const lv_point_t& p) {
    lv_area_t a; lv_obj_get_coords(l, &a);
    lv_point_t rel = { p.x - a.x1, p.y - a.y1 };
    return lv_label_get_letter_on(l, &rel, false);
}

/* Start a selection under the finger: the word it landed on. Returns false when
 * the press was not on selectable text, which leaves the popup quoting the
 * whole message. */
bool selBegin(lv_obj_t* bub) {
    lv_indev_t* ind = lv_indev_active();
    if (!ind) return false;
    lv_point_t p; lv_indev_get_point(ind, &p);
    lv_obj_t* l = labelAt(bub, p);
    if (!l) return false;

    const char* txt = lv_label_get_text(l);
    std::string s = txt ? txt : "";
    if (s.empty()) return false;
    size_t b = utf8ByteOf(s, letterAt(l, p));
    if (b >= s.size()) b = s.size() ? s.size() - 1 : 0;
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    if (ws(s[b])) return false;
    size_t from = b, to = b;
    while (from > 0 && !ws(s[from - 1])) from--;
    while (to < s.size() && !ws(s[to])) to++;

    clearSelection();
    g_selLabel  = l;
    g_selAnchor = utf8LettersTo(s, from);
    selStyle(l);
    selApply(utf8LettersTo(s, to));
    /* The drag that grows the selection is the same gesture that would scroll
     * the thread, so the thread stops scrolling until the selection is let go. */
    if (s_msgList) lv_obj_remove_flag(s_msgList, LV_OBJ_FLAG_SCROLLABLE);
    return true;
}

/* Grow the selection to the letter under the finger (a drag after the press
 * that started it). */
void selExtend() {
    if (!g_selLabel || !lv_obj_is_valid(g_selLabel)) return;
    lv_indev_t* ind = lv_indev_active();
    if (!ind) return;
    lv_point_t p; lv_indev_get_point(ind, &p);
    selApply(letterAt(g_selLabel, p));
}

/* ---- the reply the composer is holding ---- */

void applyReplyBar() {
    if (!s_replyBar) return;
    bool on  = !g_replyMid.empty() && g_atNewest;
    bool was = !lv_obj_has_flag(s_replyBar, LV_OBJ_FLAG_HIDDEN);
    if (!on) {
        lv_obj_add_flag(s_replyBar, LV_OBJ_FLAG_HIDDEN);
        /* The strip is part of the scroll stream, so its going takes the entry
         * with it — the bottom has to be re-pinned around it, both ways. */
        if (was) scrollThreadBottom(false);
        return;
    }
    const Msg* t = msgByKey(g_replyKey);
    if (s_replyWho)
        lv_label_set_text(s_replyWho,
                          ("Replying to " + (t ? authorOf(*t) : peerName(g_curPeer))).c_str());
    if (s_replyLbl)
        lv_label_set_text(s_replyLbl,
                          quoteLine(!g_replyQuote.empty() ? g_replyQuote
                                                          : (t ? shownText(*t) : std::string())).c_str());
    lv_obj_remove_flag(s_replyBar, LV_OBJ_FLAG_HIDDEN);
    if (!was) scrollThreadBottom(false);
}

void cancelReply() {
    g_replyKey.clear(); g_replyMid.clear(); g_replyQuote.clear();
    applyReplyBar();
}

/* Reply to a message, quoting `fragment` of it ("" = the whole message). An
 * outbound message has no message_id until the firmware has packed it, and
 * there is nothing to name until then. */
void startReply(const std::string& key, const std::string& fragment) {
    const Msg* m = msgByKey(key);
    std::string rid = m ? m->message_id : std::string();
    if (rid.empty()) return;
    g_replyKey   = key;
    g_replyMid   = rid;
    /* A fragment comes off the rendered lines, which have had unrenderable
     * bytes dropped out of them. Only send one that is still found in the
     * message itself — the far end looks for it there, and so does this one. */
    g_replyQuote = (!fragment.empty() && m->content.find(fragment) != std::string::npos)
                       ? fragment : std::string();
    applyReplyBar();
    /* Answering a message is the start of writing one: come back to the newest
     * page, put the entry and its quote strip on the screen, and leave the
     * cursor in the entry — including when the reply was started from a message
     * scrolled far up, or from the history overlay. */
    threadSnapNewest();
    deferFocus(s_compose);
}

/* ---- the long-press popup ---- */

void closeMsgActions() {
    if (s_msgActs && lv_obj_is_valid(s_msgActs)) lv_obj_delete(s_msgActs);
    s_msgActs = nullptr;
    g_actsKey.clear();
}

/* Everything a tap outside the popup has to undo. */
void dismissMsgActions() {
    closeMsgActions();
    clearSelection();
}

void closeMsgConfirm() {
    if (s_msgConfirm && lv_obj_is_valid(s_msgConfirm)) lv_obj_delete(s_msgConfirm);
    s_msgConfirm = nullptr;
    g_delKey.clear();
}

void showMsgDeleteConfirm(const std::string& key) {
    if (!s_thread || s_msgConfirm) return;
    g_delKey = key;

    s_msgConfirm = lv_obj_create(s_thread);
    lv_obj_remove_style_all(s_msgConfirm);
    lv_obj_set_size(s_msgConfirm, lv_pct(100), lv_pct(100));
    lv_obj_add_flag(s_msgConfirm, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_style_bg_color(s_msgConfirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_msgConfirm, LV_OPA_50, 0);
    lv_obj_add_flag(s_msgConfirm, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_msgConfirm, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* box = lv_obj_create(s_msgConfirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, lv_pct(80));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 6, 0);
    lv_obj_set_style_pad_all(box, 10, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 8, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* msg = mkLabel(box, "Delete this message? This cannot be undone.", lv_color_white());
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, lv_pct(100));

    lv_obj_t* btns = lv_obj_create(box);
    lv_obj_remove_style_all(btns);
    lv_obj_set_width(btns, lv_pct(100));
    lv_obj_set_height(btns, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 8, 0);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* del = confirmButton(btns, "Delete", lv_color_hex(0x5a2a2a));
    lv_obj_add_event_cb(del, [](lv_event_t*) {
        if (g_id >= 0 && !g_curPeer.empty() && !g_delKey.empty()) {
            /* One record: the firmware wipes it and the storage change rebuilds
             * the thread without it. */
            char k[48];
            snprintf(k, sizeof k, "lxmf.id.%d.cmd.delete", g_id);
            storageSet(k, (g_curPeer + "/" + g_delKey).c_str());
            if (g_replyKey == g_delKey) cancelReply();
        }
        closeMsgConfirm();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* cnc = confirmButton(btns, "Cancel", lv_color_hex(0x2a313a));
    lv_obj_add_event_cb(cnc, [](lv_event_t*) { closeMsgConfirm(); }, LV_EVENT_CLICKED, nullptr);
    deferFocus(cnc);
}

/* One icon button of the popup. */
lv_obj_t* actionButton(lv_obj_t* parent, const char* icon, lv_color_t tint,
                       lv_event_cb_t cb) {
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, actionIconPx() + lcdPx(12), actionIconPx() + lcdPx(8));
    lv_obj_set_style_bg_color(b, lv_color_hex(0x2a313a), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(b, 4, 0);
    lv_obj_t* img = lv_image_create(b);
    lv_obj_center(img);
    applyIcon(img, icon, actionIconPx(), tint);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), b);
    return b;
}

/* The three things a message can have done to it, over the bubble itself:
 * reply, what it is, delete. Tapping the bubble again (or scrolling, or acting)
 * takes it away. */
void showMsgActions(const std::string& key, lv_obj_t* bub) {
    if (!s_thread || !bub) return;
    closeMsgActions();
    g_actsKey = key;

    s_msgActs = lv_obj_create(s_thread);
    lv_obj_remove_style_all(s_msgActs);
    lv_obj_add_flag(s_msgActs, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(s_msgActs, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_msgActs, lv_color_hex(0x323a46), 0);
    lv_obj_set_style_bg_opa(s_msgActs, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_msgActs, 6, 0);
    lv_obj_set_style_pad_all(s_msgActs, lcdPx(2), 0);
    lv_obj_set_style_pad_column(s_msgActs, lcdPx(2), 0);
    lv_obj_set_style_border_color(s_msgActs, lv_color_hex(0x4a5563), 0);
    lv_obj_set_style_border_width(s_msgActs, 1, 0);
    lv_obj_set_flex_flow(s_msgActs, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(s_msgActs, LV_OBJ_FLAG_SCROLLABLE);

    actionButton(s_msgActs, "reply", lv_color_hex(0xd8e2ee), [](lv_event_t*) {
        std::string key = g_actsKey, frag = g_selText;
        closeMsgActions();
        clearSelection();
        startReply(key, frag);
    });
    actionButton(s_msgActs, "info", lv_color_hex(0xd8e2ee), [](lv_event_t*) {
        std::string key = g_actsKey;
        dismissMsgActions();
        showMsgDetail(key);
    });
    actionButton(s_msgActs, "trash", lv_color_hex(0xd98a8a), [](lv_event_t*) {
        std::string key = g_actsKey;
        dismissMsgActions();
        showMsgDeleteConfirm(key);
    });

    /* Over the bubble's top edge, pulled back inside the screen if the bubble
     * sits at an edge. */
    lv_obj_update_layout(s_msgActs);
    lv_obj_align_to(s_msgActs, bub, LV_ALIGN_OUT_TOP_MID, 0, -lcdPx(2));
    int32_t w = lv_obj_get_width(s_msgActs);
    int32_t x = lv_obj_get_x(s_msgActs);
    int32_t maxX = lv_obj_get_width(s_thread) - w - lcdPx(2);
    if (x > maxX) lv_obj_set_x(s_msgActs, maxX);
    if (lv_obj_get_x(s_msgActs) < lcdPx(2)) lv_obj_set_x(s_msgActs, lcdPx(2));
    if (lv_obj_get_y(s_msgActs) < HDR_H) lv_obj_align_to(s_msgActs, bub, LV_ALIGN_OUT_BOTTOM_MID, 0, lcdPx(2));
}

/* A bubble's quote block: who wrote the message being answered and the line of
 * it this reply quotes, tapping back to it. */
void addQuoteBlock(lv_obj_t* bub, const Msg& m) {
    QuoteView q = quoteFor(m);
    if (!q.have) return;

    lv_obj_t* wrap = lv_obj_create(bub);
    lv_obj_remove_style_all(wrap);
    lv_obj_set_width(wrap, LV_SIZE_CONTENT);
    lv_obj_set_height(wrap, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(wrap, 228, 0);
    lv_obj_set_style_bg_color(wrap, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(wrap, LV_OPA_20, 0);
    lv_obj_set_style_radius(wrap, 3, 0);
    lv_obj_set_style_pad_all(wrap, lcdPx(2), 0);
    lv_obj_set_style_pad_left(wrap, lcdPx(4), 0);
    lv_obj_set_style_border_color(wrap, lv_color_hex(0xc8d4e2), 0);
    lv_obj_set_style_border_width(wrap, lcdPx(2), 0);
    lv_obj_set_style_border_side(wrap, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_margin_bottom(wrap, lcdPx(2), 0);
    lv_obj_set_flex_flow(wrap, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);

    if (!q.key.empty()) {
        lv_obj_t* who = lv_label_create(wrap);
        lv_obj_set_style_text_font(who, kFontSmall, 0);
        lv_obj_set_style_text_color(who, lv_color_hex(0xb9c9dd), 0);
        lv_label_set_text(who, q.who.c_str());
    }
    lv_obj_t* line = lv_label_create(wrap);
    lv_obj_set_style_text_font(line, kFontSmall, 0);
    lv_obj_set_style_text_color(line, lv_color_hex(0xc8c8c8), 0);
    lv_label_set_long_mode(line, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(line, 220, 0);
    lv_label_set_text(line, q.text.empty() ? "Replying to a message" : q.text.c_str());

    /* Only a quote we can reach leads anywhere. */
    if (!q.key.empty()) {
        lv_obj_add_flag(wrap, LV_OBJ_FLAG_CLICKABLE);
        bindPeer(wrap, [](lv_event_t* e) {
            auto* key = (std::string*)lv_event_get_user_data(e);
            if (key) jumpToKey(*key);
        }, q.key);
    }
}

/* Extra gap above a bubble, scaled with the UI zoom: 1px baseline between all
 * balloons, +3px when it's more than 15 min since the previous message. */
int bubbleTopMargin(long prevAnchor, long curAnchor) {
    int m = lcdPx(1);
    if (prevAnchor > 0 && curAnchor > 0 && (curAnchor - prevAnchor) > 15 * 60)
        m += lcdPx(3);
    return m;
}

/* `prev` is the message rendered above this one, if any: a group member's name
 * heads only the first bubble of a run of theirs, as Signal does. */
BubbleRef addBubble(const Msg& m, int topMargin, lv_obj_t* container = nullptr,
                    const Msg* prev = nullptr) {
    lv_obj_t* row = lv_obj_create(container ? container : s_bubbles);
    lv_obj_remove_style_all(row);
    lv_obj_set_style_margin_top(row, topMargin, 0);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, m.in ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    /* A notice from the group itself ("Ann added Bob"): a small centred line,
     * no balloon. Its label stands where a bubble's meta row would, two levels
     * under the row, so the lookups that find a row by its meta find this one.
     * A long press offers only deleting it. */
    if (isGroupNotice(m) || isSdNotice(m)) {
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
        lv_obj_t* wrap = lv_obj_create(row);
        lv_obj_remove_style_all(wrap);
        lv_obj_set_size(wrap, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(wrap, 2, 0);
        lv_obj_remove_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* l = lv_label_create(wrap);
        lv_obj_set_style_text_font(l, kFontSmall, 0);
        lv_obj_set_style_text_color(l, lv_color_hex(0x8a93a0), 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_max_width(l, 240, 0);
        lv_label_set_text(l, isSdNotice(m) ? sdNoticeText(m).c_str()
                                           : printable(m.content, false).c_str());
        lv_obj_add_flag(wrap, LV_OBJ_FLAG_CLICKABLE);
        auto* k = new std::string(m.key);
        lv_obj_add_event_cb(wrap, [](lv_event_t* e) {
            auto* key = (std::string*)lv_event_get_user_data(e);
            if (key) showMsgDeleteConfirm(*key);
        }, LV_EVENT_LONG_PRESSED, k);
        lv_obj_add_event_cb(wrap, [](lv_event_t* e) {
            delete (std::string*)lv_event_get_user_data(e);
        }, LV_EVENT_DELETE, k);
        return BubbleRef{ m.key, m.status, m.tries, l };
    }

    /* A message whose timer differs from the last one heard: the change it
     * makes is said above it, as if its notice had come first. */
    if (m.sd_note == LXMF_SD_NOTE_SET) {
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                              m.in ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START);
        lv_obj_t* l = lv_label_create(row);
        lv_obj_set_width(l, lv_pct(100));
        lv_obj_set_style_pad_ver(l, 2, 0);
        lv_obj_set_style_text_font(l, kFontSmall, 0);
        lv_obj_set_style_text_color(l, lv_color_hex(0x8a93a0), 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_label_set_text(l, sdNoticeText(m).c_str());
    }

    lv_obj_t* bub = lv_obj_create(row);
    lv_obj_remove_style_all(bub);
    lv_obj_set_width(bub, LV_SIZE_CONTENT);
    lv_obj_set_height(bub, LV_SIZE_CONTENT);
    lv_obj_set_style_min_width(bub, 60, 0);           /* fit a timestamp even under a 2-char message */
    lv_obj_set_style_max_width(bub, 240, 0);          /* fixed px — a pct of a content-sized chain collapses */
    lv_obj_set_style_bg_color(bub, m.in ? lv_color_hex(0x2a313a) : lv_color_hex(0x2563a0), 0);
    lv_obj_set_style_bg_opa(bub, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bub, 6, 0);
    lv_obj_set_style_pad_ver(bub, 1, 0);
    lv_obj_set_style_pad_hor(bub, 6, 0);
    lv_obj_set_flex_flow(bub, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(bub, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(bub, LV_OBJ_FLAG_SCROLLABLE);

    /* A group's copy of a member's message: the member's name heads the balloon
     * and the "<name>: " the group wrote for clients that know nothing of groups
     * comes off the text. */
    bool grp = fromGroupMember(m);
    std::string body;
    std::string pfx = grp ? splitGroupPrefix(m.content, body) : std::string();
    if (!grp) body = m.content;
    if (grp && !(prev && fromGroupMember(*prev) && prev->group_from == m.group_from)) {
        lv_obj_t* who = lv_label_create(bub);
        lv_obj_set_style_text_font(who, kFontSmall, 0);
        lv_obj_set_style_text_color(who, senderColor(m.group_from), 0);
        lv_label_set_text(who, groupSenderName(m, pfx).c_str());
    }

    /* What this message replies to, at the head of the balloon — the same block
     * the composer showed while it was being written. */
    addQuoteBlock(bub, m);

    if (m.body_absent) {
        /* The proxy server withheld this body — it is over the link's inline
         * threshold. Offer the download instead of the text: a tap asks for it,
         * and the bubble fills in when it lands. The size is why the offer is
         * worth making rather than pushing it unasked. */
        char lbl[64];
        std::snprintf(lbl, sizeof lbl, LV_SYMBOL_DOWNLOAD "  Download %ld bytes",
                      m.body_size);
        lv_obj_t* dl = lv_label_create(bub);
        lv_obj_set_style_text_font(dl, kFontSmall, 0);
        lv_obj_set_style_text_color(dl, lv_color_hex(0xc0d8f0), 0);
        lv_label_set_text(dl, lbl);
        lv_obj_add_flag(dl, LV_OBJ_FLAG_CLICKABLE);
        /* An inbound record is keyed by its message id, so peer/key is all the
         * fetch needs. */
        bindPeer(dl, [](lv_event_t* e) {
            auto* pk = (std::string*)lv_event_get_user_data(e);
            if (!pk || g_id < 0) return;
            char k[48];
            std::snprintf(k, sizeof k, "lxmf.id.%d.cmd.fetch", g_id);
            storageSet(k, pk->c_str());
        }, m.peer + "/" + m.key);
    } else {
        addBubbleText(bub, body);                     /* text + tappable Nomad links, wrapped to 228 */
    }

    /* Meta row: status name + timestamp + delivery glyph. CONTENT-sized (not
     * full-width) so it becomes a lower bound on the bubble width — a bubble under
     * a tiny message ("test") grows to fit the whole line instead of clipping the
     * time/checkmarks. Re-rendered via fillMeta on a status change. */
    lv_obj_t* meta = lv_obj_create(bub);
    lv_obj_remove_style_all(meta);
    lv_obj_set_width(meta, LV_SIZE_CONTENT);
    lv_obj_set_height(meta, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(meta, 4, 0);
    /* Sit the line 3px right of the text column, into the bubble's own right
     * padding — the delivery tick is the last item at ALL widths, and 6px of
     * pad reads as too much air between it and the balloon's edge. Inside the
     * bubble, so nothing clips. */
    lv_obj_set_style_translate_x(meta, lcdPx(3), 0);
    lv_obj_set_style_margin_top(meta, lv_font_get_line_height(kFont) / 3, 0);   /* ~⅓-line gap above */
    lv_obj_remove_flag(meta, LV_OBJ_FLAG_SCROLLABLE);
    fillMeta(meta, m);
    layoutMeta(bub, meta, m.status);

    /* Long-press a bubble → the three actions over it, selecting the word under
     * the finger on the way if it landed on text. Clickable so LVGL raises the
     * long press; the record key rides as freed-with-widget user_data. */
    lv_obj_add_flag(bub, LV_OBJ_FLAG_CLICKABLE);
    bindMsgDetail(bub, m.key);

    BubbleRef r{ m.key, m.status, m.tries, meta };
    if (sdTimed(m)) r.sdStep = sdStep(m.self_destruct, m.opened_ts, (long)time(nullptr));
    r.sdWarn = m.sd_note == LXMF_SD_NOTE_UNSUPPORTED;
    return r;
}

/* ---- day separators (anchored to recv_ts) + floating sticky date ---- */

bool sameLocalDay(long a, long b) {
    if (a <= 0 || b <= 0) return a == b;
    time_t ta = a, tb = b; struct tm x{}, y{};
    localtime_r(&ta, &x); localtime_r(&tb, &y);
    return x.tm_year == y.tm_year && x.tm_yday == y.tm_yday;
}
void dayLabel(long recv_ts, char* buf, size_t n) {
    buf[0] = 0;
    if (recv_ts > 0) { time_t t = recv_ts; struct tm tmv {}; localtime_r(&t, &tmv);
                       strftime(buf, n, "%a %d %b", &tmv); }
}

/* A centered date pill in the bubble column, before the first message of a day.
 * `anchor` is recv_ts (or ts when recv_ts is unset) — the caller guarantees > 0,
 * so the pill is never an empty (grey-circle) label. Distinct pale-yellow look.
 * `continued` appends " (continued)" — used on the window's top separator when
 * earlier messages of the same date sit above the loaded window. */
void addDateSep(long anchor, bool continued = false, lv_obj_t* container = nullptr,
                std::vector<std::pair<lv_obj_t*, long>>* seps = nullptr) {
    char buf[48]; dayLabel(anchor, buf, sizeof buf);
    if (continued) { size_t n = strlen(buf); snprintf(buf + n, sizeof buf - n, " (continued)"); }
    lv_obj_t* wrap = lv_obj_create(container ? container : s_bubbles);
    lv_obj_remove_style_all(wrap);
    lv_obj_set_width(wrap, lv_pct(100));
    lv_obj_set_height(wrap, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(wrap, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wrap, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(wrap, 3, 0);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* pill = lv_label_create(wrap);
    lv_obj_set_style_text_font(pill, kFontSmall, 0);
    lv_obj_set_style_text_color(pill, lv_color_black(), 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0xffffcc), 0);   /* nearest RGB565 pale yellow */
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pill, 4, 0);
    lv_obj_set_style_pad_hor(pill, 8, 0);
    lv_obj_set_style_pad_ver(pill, 1, 0);
    lv_label_set_text(pill, buf);
    (seps ? *seps : g_dateSeps).push_back({ wrap, anchor });
}

void stickyFadeCb(lv_timer_t*) {
    g_stickyFadeTimer = nullptr;
    if (s_stickyDate) lv_obj_fade_out(s_stickyDate, 400, 0);
}

/* On scroll: float the day of the content at the top of the viewport as a pill —
 * always a date while scrolling, suppressed only when that day's own inline
 * separator is itself at the top (it's already showing the date). Re-arms the 2 s
 * fade. (The "(continued)" marker lives on the fixed top-of-window separator, not
 * here.) Parameterized on the scrolling list / bubble column / seps so the resident
 * page and the history overlay share one pill (s_stickyDate lives above both). */
void updateStickyFor(lv_obj_t* list, lv_obj_t* bubbles,
                     std::vector<std::pair<lv_obj_t*, long>>& seps) {
    if (!s_stickyDate || !list || !bubbles) return;
    if (seps.empty()) { lv_obj_add_flag(s_stickyDate, LV_OBJ_FLAG_HIDDEN); return; }
    int32_t top    = lv_obj_get_scroll_y(list);
    int32_t bubOff = lv_obj_get_y(bubbles);
    long    curDay = 0;
    bool    haveCur = false, sepAtTop = false;
    long    firstDay = 0;                                    /* oldest sep = topmost content's day */
    for (auto& s : seps) {
        if (!lv_obj_is_valid(s.first)) continue;
        int32_t y = bubOff + lv_obj_get_y(s.first);
        if (firstDay == 0) firstDay = s.second;              /* seps are oldest-first */
        if (y <= top + 1) { curDay = s.second; haveCur = true; }   /* last day above the top */
        if (y >= top && y <= top + 26) sepAtTop = true;      /* an inline separator is at the top */
    }
    if (!haveCur) curDay = firstDay;                         /* scrolled above the first separator */
    if (curDay <= 0 || sepAtTop) {                           /* no date to show / inline sep is doing it */
        lv_anim_del(s_stickyDate, nullptr);
        lv_obj_add_flag(s_stickyDate, LV_OBJ_FLAG_HIDDEN);   /* instant, not a fade — no mid-scroll flicker */
        return;
    }
    char buf[32]; dayLabel(curDay, buf, sizeof buf);
    lv_label_set_text(s_stickyLbl, buf);
    lv_anim_del(s_stickyDate, nullptr);                      /* cancel a running fade */
    lv_obj_set_style_opa(s_stickyDate, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_stickyDate, LV_OBJ_FLAG_HIDDEN);
    if (g_stickyFadeTimer) lv_timer_reset(g_stickyFadeTimer);
    else { g_stickyFadeTimer = lv_timer_create(stickyFadeCb, 2000, nullptr);
           lv_timer_set_repeat_count(g_stickyFadeTimer, 1); }
}

/* Whichever page is on screen drives the pill (only one is visible at a time). */
void updateStickyDate() {
    if (s_histWrap && !lv_obj_has_flag(s_histWrap, LV_OBJ_FLAG_HIDDEN))
        updateStickyFor(s_histList, s_histBubbles, g_histDateSeps);
    else
        updateStickyFor(s_msgList, s_bubbles, g_dateSeps);
}

/* The unsupported-timer warning is up while any message that earned it is in
 * the viewport; the date pill moves down under it. */
void updateSdWarn() {
    if (!s_sdWarn) return;
    bool hist = s_histWrap && !lv_obj_has_flag(s_histWrap, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t* list = hist ? s_histList : s_msgList;
    lv_obj_t* bubs = hist ? s_histBubbles : s_bubbles;
    const std::vector<BubbleRef>& refs = hist ? g_histRefs : g_bubbles;
    bool show = false;
    if (list && bubs) {
        int32_t top = lv_obj_get_scroll_y(list), h = lv_obj_get_height(list);
        int32_t off = lv_obj_get_y(bubs);
        for (auto& r : refs) {
            if (!r.sdWarn || !r.meta || !lv_obj_is_valid(r.meta)) continue;
            lv_obj_t* row = lv_obj_get_parent(lv_obj_get_parent(r.meta));
            if (!row) continue;
            int32_t y = off + lv_obj_get_y(row);
            if (y + lv_obj_get_height(row) > top && y < top + h) { show = true; break; }
        }
    }
    int32_t dateY = HDR_H + 3;
    if (show) {
        lv_label_set_text(s_sdWarnLbl, (std::string(LV_SYMBOL_WARNING " ") + peerName(g_curPeer) +
                                        " does not support disappearing messages").c_str());
        lv_obj_remove_flag(s_sdWarn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_update_layout(s_sdWarn);
        dateY += lv_obj_get_height(s_sdWarn) + 2;
    } else {
        lv_obj_add_flag(s_sdWarn, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_stickyDate) lv_obj_align(s_stickyDate, LV_ALIGN_TOP_MID, 0, dateY);
}

/* Once a second while a conversation on a timer is open: the faces move on,
 * and what has run out goes (rebuildThread purges it first). */
void sdTickCb(lv_timer_t*) {
    if (!s_thread || lv_obj_has_flag(s_thread, LV_OBJ_FLAG_HIDDEN) || g_curPeer.empty()) return;
    if (!sdTimeValid()) return;
    for (auto& m : g_msgs)
        if (m.peer == g_curPeer && sdTimed(m)) { rebuildThread(); return; }
}

/* Before anything of the open conversation is drawn: what has run out of time
 * is dropped from the model (keeping the page windows on the messages they
 * held) and the firmware is asked to delete it. */
void sdPurge() {
    if (g_id < 0 || g_curPeer.empty() || !sdTimeValid()) return;
    long now = (long)time(nullptr);
    size_t lo = g_winLo, hi = g_winHi, hlo = h_winLo, hhi = h_winHi;
    size_t ix = 0;                     /* the message's place before any went */
    bool any = false;
    for (auto it = g_msgs.begin(); it != g_msgs.end(); ix++) {
        if (it->peer != g_curPeer) { ++it; ix--; continue; }
        if (!sdExpired(*it, now)) { ++it; continue; }
        if (g_replyKey == it->key) cancelReply();
        if (ix < lo) g_winLo--;
        if (ix < hi) g_winHi--;
        if (ix < hlo) h_winLo--;
        if (ix < hhi) h_winHi--;
        it = g_msgs.erase(it);
        any = true;
    }
    if (any) {
        char k[48];
        snprintf(k, sizeof k, "lxmf.id.%d.cmd.expire", g_id);
        storageSet(k, g_curPeer.c_str());
    }
}

/* A message on a timer starts it the first time it is drawn. */
void sdMarkOpened(const std::vector<const Msg*>& ms) {
    if (g_id < 0 || !sdTimeValid()) return;
    long now = (long)time(nullptr);
    bool open = false;
    for (const Msg* c : ms) {
        if (!sdTimed(*c) || c->opened_ts > 0) continue;
        Msg* m = const_cast<Msg*>(c);
        m->opened_ts = now;
        char k[160];
        snprintf(k, sizeof k, "s.lxmf.id.%d.msgs.%s.%s.opened_ts", g_id, m->peer.c_str(),
                 m->key.c_str());
        if (!open) { storageBegin(); open = true; }
        storageSet(k, (int)now);
    }
    if (open) storageEnd();
}

void rebuildThread() {
    if (!s_bubbles || g_curPeer.empty()) return;
    refreshFont();
    sdPurge();

    /* Order = arrival order = the record store's arena order (g_msgs is loaded in
       that order). We deliberately do NOT sort by ts: the ESP RTC drifts too far
       to order messages reliably, whereas insertion order is exactly "as
       received/sent". This also keeps new messages strictly at the end, so the
       reconcile below only ever appends. */
    std::vector<const Msg*> all;
    all.reserve(g_msgs.size());
    for (auto& m : g_msgs) if (m.peer == g_curPeer) all.push_back(&m);
    size_t total = all.size();

    /* Only the [g_winLo, g_winHi) window is rendered. While pinned to newest the
       bottom edge follows total, so a live arrival appends into the window (the
       reconcile stays append-only); paging back bounds the window and freezes it
       until you navigate. */
    if (g_atNewest) g_winHi = total;
    if (g_winHi > total) g_winHi = total;
    if (g_winLo > g_winHi) g_winLo = g_winHi;
    updatePageButtons(total);

    std::vector<const Msg*> ms(all.begin() + g_winLo, all.begin() + g_winHi);
    sdMarkOpened(ms);

    /* Date anchor = recv_ts, or ts when recv_ts is unset (an optimistic just-sent
       bubble, or anything an older writer left at 0) — so a message never produces
       an empty (grey-circle) separator. prevAnchor(i) is the message above ms[i]
       (or above the window when i == 0). */
    auto anchorOf   = [](const Msg* m) -> long { return m->recv_ts > 0 ? m->recv_ts : m->ts; };
    auto prevAnchor = [&](size_t i) -> long {
        if (i > 0) return anchorOf(ms[i - 1]);
        return g_winLo > 0 ? anchorOf(all[g_winLo - 1]) : 0;
    };
    auto prevMsg = [&](size_t i) -> const Msg* {
        if (i > 0) return ms[i - 1];
        return g_winLo > 0 ? all[g_winLo - 1] : nullptr;
    };
    /* Add a date separator before ms[i] when the day changes. The window's first
       message (i == 0) ALWAYS gets one so the top of the scroll always carries a
       date — marked "(continued)" when the message just above the window shares
       that date (earlier same-day messages are still off-window, load-earlier). */
    auto maybeSep = [&](size_t i) {
        long a = anchorOf(ms[i]);
        if (a <= 0) return;
        if (i == 0) addDateSep(a, g_winLo > 0 && sameLocalDay(prevAnchor(0), a));
        else if (!sameLocalDay(prevAnchor(i), a)) addDateSep(a);
    };

    bool wasAtBottom = threadAtBottom();   /* pinned to newest before this update? */

    /* Reconcile against the rendered bubbles instead of clear+rebuild. If the
       existing bubbles are a prefix of the current message list, update any
       changed stage glyph in place and append the newcomers — one widget per new
       message, not a wholesale rebuild of the (possibly huge) thread. Only a
       structural change (delete/reorder) falls back to a full rebuild. */
    size_t common = std::min(ms.size(), g_bubbles.size());
    size_t matchN = 0;
    while (matchN < common && ms[matchN]->key == g_bubbles[matchN].mid) matchN++;

    if (matchN == g_bubbles.size()) {                    /* existing bubbles are a prefix */
        bool resized = false;
        long now = (long)time(nullptr);
        for (size_t i = 0; i < g_bubbles.size(); i++) {
            int step = sdTimed(*ms[i]) ? sdStep(ms[i]->self_destruct, ms[i]->opened_ts, now) : 0;
            if (ms[i]->status != g_bubbles[i].status || ms[i]->tries != g_bubbles[i].tries ||
                step != g_bubbles[i].sdStep) {
                if (isGroupNotice(*ms[i]) || isSdNotice(*ms[i])) continue;   /* no meta row */
                fillMeta(g_bubbles[i].meta, *ms[i]);     /* status name + glyph re-render */
                layoutMeta(lv_obj_get_parent(g_bubbles[i].meta), g_bubbles[i].meta, ms[i]->status);
                g_bubbles[i].status = ms[i]->status;
                g_bubbles[i].tries  = ms[i]->tries;
                g_bubbles[i].sdStep = step;
                resized = true;                          /* the hug/unhug changes bubble height */
            }
        }
        bool appended = false;
        for (size_t i = g_bubbles.size(); i < ms.size(); i++) {
            maybeSep(i);
            g_bubbles.push_back(addBubble(*ms[i], bubbleTopMargin(prevAnchor(i), anchorOf(ms[i])),
                                          nullptr, prevMsg(i)));
            appended = true;
        }
        /* Re-pin the composer on ANY height change — a new bubble OR a status
         * re-render that grows/shrinks an existing one (post-delivery hug) — else
         * a shrink lifts the entry off the bottom. */
        if (appended || resized) {
            if (wasAtBottom) scrollThreadBottom(false);  /* stay pinned to newest */
            else             updateThreadDownVis();       /* scrolled up reading history — don't yank */
        }
        if (appended && wasAtBottom && lcdAwake()) markRead(g_curPeer);   /* new msg in view → keep unread at 0 */
        updateSdWarn();
        return;
    }

    /* Fallback: structural change or a different conversation — full rebuild.
     * Every bubble goes, so anything anchored to one goes with it. */
    dismissMsgActions();
    lv_obj_clean(s_bubbles);
    g_linkTargets.clear();           /* link widgets are gone with the cleaned bubbles */
    g_dateSeps.clear();              /* separator widgets went with the clean */
    g_bubbles.clear();
    for (size_t i = 0; i < ms.size(); i++) {
        maybeSep(i);
        g_bubbles.push_back(addBubble(*ms[i], bubbleTopMargin(prevAnchor(i), anchorOf(ms[i])),
                                      nullptr, prevMsg(i)));
    }
    scrollThreadBottom(false);                          /* newest + compose at bottom */
    updateSdWarn();
}

/* ---- history overlay (older messages, browsed off the resident newest page) ---- */

void updateHistButtons(size_t /*total*/) {
    if (s_histEarlier) { if (h_winLo > 0) lv_obj_remove_flag(s_histEarlier, LV_OBJ_FLAG_HIDDEN);
                         else              lv_obj_add_flag(s_histEarlier, LV_OBJ_FLAG_HIDDEN); }
    /* "Load newer" shows when the window doesn't reach the resident boundary. No
     * count — it excludes the resident's own messages, so any number would mislead. */
    if (s_histNewer) { if (h_winHi < g_winLo) lv_obj_remove_flag(s_histNewer, LV_OBJ_FLAG_HIDDEN);
                       else                    lv_obj_add_flag(s_histNewer, LV_OBJ_FLAG_HIDDEN); }
}

/* Render the [h_winLo, h_winHi) window into the overlay. Read-only (no reconcile):
 * a page of history is a static snapshot, cleaned and rebuilt on each paging. The
 * top separator gets "(continued)" when the message just above the window shares
 * its day, exactly as the resident page does. */
void renderHistory() {
    if (!s_histBubbles || g_curPeer.empty()) return;
    sdPurge();
    std::vector<const Msg*> all;
    for (auto& m : g_msgs) if (m.peer == g_curPeer) all.push_back(&m);
    size_t total = all.size();
    if (h_winHi > g_winLo) h_winHi = g_winLo;   /* never overlap the resident page */
    if (h_winHi > total)   h_winHi = total;
    if (h_winLo > h_winHi)  h_winLo = h_winHi;

    lv_obj_clean(s_histBubbles);
    g_histDateSeps.clear();
    g_histRefs.clear();

    std::vector<const Msg*> ms(all.begin() + h_winLo, all.begin() + h_winHi);
    sdMarkOpened(ms);
    auto anchorOf   = [](const Msg* m) -> long { return m->recv_ts > 0 ? m->recv_ts : m->ts; };
    auto prevAnchor = [&](size_t i) -> long {
        if (i > 0) return anchorOf(ms[i - 1]);
        return h_winLo > 0 ? anchorOf(all[h_winLo - 1]) : 0;
    };
    auto prevMsg = [&](size_t i) -> const Msg* {
        if (i > 0) return ms[i - 1];
        return h_winLo > 0 ? all[h_winLo - 1] : nullptr;
    };
    auto maybeSep = [&](size_t i) {
        long a = anchorOf(ms[i]);
        if (a <= 0) return;
        if (i == 0) addDateSep(a, h_winLo > 0 && sameLocalDay(prevAnchor(0), a), s_histBubbles, &g_histDateSeps);
        else if (!sameLocalDay(prevAnchor(i), a)) addDateSep(a, false, s_histBubbles, &g_histDateSeps);
    };
    for (size_t i = 0; i < ms.size(); i++) {
        maybeSep(i);
        g_histRefs.push_back(addBubble(*ms[i], bubbleTopMargin(prevAnchor(i), anchorOf(ms[i])),
                                       s_histBubbles, prevMsg(i)));
    }
    updateHistButtons(total);
    lv_obj_update_layout(s_histList);
    /* Land on the message this page was opened for (a conversation reopened where
     * it was left), else on the join with the resident page. */
    lv_obj_t* row = bubbleRow(g_histRefs, g_histAnchor);
    if (row) lv_obj_scroll_to_y(s_histList, lv_obj_get_y(s_histBubbles) + lv_obj_get_y(row), LV_ANIM_OFF);
    else     lv_obj_scroll_to_y(s_histList, LV_COORD_MAX, LV_ANIM_OFF);
    g_histAnchor.clear();
    updateSdWarn();
}

/* Show the overlay on the page holding `ix` (an index into the curPeer slice),
 * hiding the resident page (it stays built), and land on `mid` — empty lands on
 * the page's join with the resident one. Pages back from the resident boundary
 * in the same PAGE_SIZE steps "load earlier" walks, so a reader coming back to a
 * conversation returns to the page they were actually on. */
void openHistoryAt(size_t ix, const std::string& mid) {
    if (!s_histWrap || g_winLo == 0) return;
    h_winHi = g_winLo;
    h_winLo = h_winHi > PAGE_SIZE ? h_winHi - PAGE_SIZE : 0;
    while (h_winLo > ix) {
        h_winHi = h_winLo;
        h_winLo = h_winHi > PAGE_SIZE ? h_winHi - PAGE_SIZE : 0;
    }
    g_histAnchor = mid;
    if (s_stickyDate) lv_obj_add_flag(s_stickyDate, LV_OBJ_FLAG_HIDDEN);
    if (s_msgList)    lv_obj_add_flag(s_msgList,    LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_histWrap, LV_OBJ_FLAG_HIDDEN);   /* show FIRST — a hidden list can't lay out */
    renderHistory();                                      /* then render + land */
}

/* "Load earlier": the page just before the resident's oldest, at its bottom.
 * No-op when nothing older exists. */
void openHistory() {
    if (!s_histWrap || g_winLo == 0) return;
    openHistoryAt(g_winLo - 1, "");
}

/* Hide the overlay and reveal the resident newest page — instant, no re-render. */
void closeHistory() {
    if (!s_histWrap || lv_obj_has_flag(s_histWrap, LV_OBJ_FLAG_HIDDEN)) return;
    lv_obj_add_flag(s_histWrap, LV_OBJ_FLAG_HIDDEN);
    if (s_msgList) lv_obj_remove_flag(s_msgList, LV_OBJ_FLAG_HIDDEN);
}

/* ---- list rendering (two tabs: Contacts + On the Mesh) ---- */

struct Conv {
    std::string peer, preview;
    long ts = 0; int unread = 0; long read_ts = 0; int count = 0;
    bool kept = false;           /* a contact with its messages deleted */
    bool group = false;          /* the peer is a group */
    bool preview_mine = false;   /* the preview is the last message whichever way
                                 * it went; this is which way, so the row can
                                 * put "You: " in front of ours */
};

/* Conversation list built from the maintained directory (contacts.<peer>.*),
   NOT by walking messages — O(conversations), and it touches only the small
   cJSON contacts subtree, never the record store. Populated via storageForEach
   into g_convScan (function-pointer callback, so a file-scope accumulator). */
std::vector<Conv> g_convScan;
void convCb(const char* key, const char* val) {
    /* key = "s.lxmf.id.N.contacts.<peer>.<field>" */
    const char* rest = strstr(key, ".contacts.");
    if (!rest) return;
    rest += sizeof(".contacts.") - 1;
    const char* dot = strchr(rest, '.');
    if (!dot) return;
    std::string peer(rest, dot - rest);
    const char* field = dot + 1;
    if (strchr(field, '.')) return;   /* leaf field only */
    /* Leaves of one peer arrive contiguously (per-record store / sorted walk),
     * so only the last accumulator can match — O(1) per leaf, not O(N). */
    Conv* c = (!g_convScan.empty() && g_convScan.back().peer == peer)
                  ? &g_convScan.back() : nullptr;
    if (!c) { Conv nc; nc.peer = peer; g_convScan.push_back(std::move(nc)); c = &g_convScan.back(); }
    if      (!strcmp(field, "count"))   c->count   = val ? atoi(val) : 0;
    else if (!strcmp(field, "last_ts")) c->ts      = val ? atol(val) : 0;
    else if (!strcmp(field, "unread"))  c->unread  = val ? atoi(val) : 0;
    else if (!strcmp(field, "read_ts")) c->read_ts = val ? atol(val) : 0;
    else if (!strcmp(field, "preview")) c->preview = val ? val : "";
    else if (!strcmp(field, "preview_mine")) c->preview_mine = val && atoi(val) != 0;
    else if (!strcmp(field, "kept"))    c->kept    = val && atoi(val) != 0;
    else if (!strcmp(field, "group"))   c->group   = val && atoi(val) != 0;
}

/* Compact "time since" badge shown at the right of every row: how long ago we
 * last heard this dest announce. Chat-app style — s / m(inutes) / h / d / w / y.
 * Empty string (drawn as nothing) when we've never heard it. */
/* Monotonic seconds since boot — the domain announce stamps live in (lxmf.cpp
 * writes them from esp_timer, not wall time, so an offline device still ages
 * them correctly). Age math must diff against this, NOT time(nullptr): mixing a
 * wall-clock now with a since-boot stamp yields a ~epoch-sized age, which made
 * the on-mesh expiry filter reject every announce (empty "On the Mesh" tab). */
long nowMonoS() { return (long)(esp_timer_get_time() / 1000000); }

std::string relAge(long secs) {
    if (secs < 0) secs = 0;
    char b[12];
    if      (secs < 60)          snprintf(b, sizeof b, "%lds", secs);
    else if (secs < 3600)        snprintf(b, sizeof b, "%ldm", secs / 60);
    else if (secs < 86400)       snprintf(b, sizeof b, "%ldh", secs / 3600);
    else if (secs < 7*86400L)    snprintf(b, sizeof b, "%ldd", secs / 86400L);
    else if (secs < 365*86400L)  snprintf(b, sizeof b, "%ldw", secs / (7*86400L));
    else                         snprintf(b, sizeof b, "%ldy", secs / (365*86400L));
    return b;
}

/* Last-heard-announce timestamp for a dest (0 = never). g_anns is kept sorted by
 * .last descending, so the first hit is the most recent. */
long lastAnnounce(const std::string& peer) {
    auto it = g_annIx.find(peer);
    return it != g_annIx.end() ? g_anns[it->second].last : 0;
}

/* ---- contact info page (mirrors the web ContactCard) ----
 * A full-size page on the app layer showing peer name, the destination hash
 * grouped in fours for eye comparison, the last-heard line, and the
 * delete flow (choice, then confirm). The screen it covers is
 * hidden while it's up (so keyboard focus can't reach covered widgets) and
 * restored by the back chevron — thread or list, whichever opened it. */

/* ---- propagation-node list model (s.lxmf.pn.<i>, client-owned) ----
 * Index-ordered global list of classic lxmf.propagation nodes; a slot whose
 * hash isn't 32-hex counts as free. The firmware only reads these keys, so
 * every mutation here is a plain rewrite of the list. */

const int PN_MAX = 8;

/* The propagation-node list, read-only. The settings collection owns editing it
 * (lxmf.cpp, the lxmf.pnode.* sentinels); what the app still needs is the names,
 * for the "send via node" picker on the compose screen. */
struct PnEntry { std::string hash, name; bool check; };

std::vector<PnEntry> pnList() {
    std::vector<PnEntry> out;
    for (int i = 0; i < PN_MAX; i++) {
        char k[40];
        snprintf(k, sizeof k, "s.lxmf.pn.%d.hash", i);
        std::string h = storageGetStr(k, "");
        if (h.size() != 32) continue;
        PnEntry e;
        e.hash = h;
        snprintf(k, sizeof k, "s.lxmf.pn.%d.name", i);
        e.name = storageGetStr(k, "");
        snprintf(k, sizeof k, "s.lxmf.pn.%d.check", i);
        e.check = storageGetInt(k, 1) != 0;
        out.push_back(std::move(e));
    }
    return out;
}

/* Short display label for a node: its name, else the hash's first 8 hex. */
std::string pnLabel(const PnEntry& e) {
    return e.name.empty() ? e.hash.substr(0, 8) + ".." : e.name;
}

std::string groupHash(const std::string& h) {
    std::string out;
    out.reserve(h.size() + h.size() / 4);
    for (size_t i = 0; i < h.size(); i++) {
        if (i && i % 4 == 0) out += ' ';
        out += h[i];
    }
    return out;
}

/* ---- groups ----
 * A group is an identity slot of its own (`s.lxmf.id.<g>.kind = group`) from
 * which the firmware fans each member's message out to the others. This app
 * creates one from the open account's contacts and, on the owner's device,
 * administers its members from the group's contact page. Every action is a
 * command key the firmware consumes: lxmf.cmd.group_new / group_delete and
 * lxmf.id.<g>.cmd.member_add / member_del. */

void showGroupPage(int slot, const std::string& groupPeer);

/* One contact record, as the group screens need it. */
struct CRec {
    std::string peer, name, nick;
    bool member = false, group = false, kept = false;
    int count = 0;
};
std::vector<CRec> g_crScan;
void crCb(const char* key, const char* val) {
    const char* rest = strstr(key, ".contacts.");
    if (!rest) return;
    rest += sizeof(".contacts.") - 1;
    const char* dot = strchr(rest, '.');
    if (!dot) return;
    std::string peer(rest, dot - rest);
    const char* field = dot + 1;
    if (strchr(field, '.')) return;
    CRec* c = (!g_crScan.empty() && g_crScan.back().peer == peer) ? &g_crScan.back() : nullptr;
    if (!c) { CRec r; r.peer = peer; g_crScan.push_back(std::move(r)); c = &g_crScan.back(); }
    if      (!strcmp(field, "display_name")) c->name   = val ? val : "";
    else if (!strcmp(field, "nick"))         c->nick   = val ? val : "";
    else if (!strcmp(field, "member"))       c->member = val && atoi(val) != 0;
    else if (!strcmp(field, "group"))        c->group  = val && atoi(val) != 0;
    else if (!strcmp(field, "kept"))         c->kept   = val && atoi(val) != 0;
    else if (!strcmp(field, "count"))        c->count  = val ? atoi(val) : 0;
}
std::vector<CRec> scanContacts(int slot) {
    g_crScan.clear();
    char pre[48];
    snprintf(pre, sizeof pre, "s.lxmf.id.%d.contacts", slot);
    storageForEach(pre, crCb);
    std::vector<CRec> out;
    out.swap(g_crScan);
    return out;
}

/* One of this device's own addresses, account or group. */
bool isOwnDest(const std::string& peer) {
    for (int n = 0; n < LXMF_MAX_IDENTITIES; n++) {
        char k[40];
        snprintf(k, sizeof k, "lxmf.id.%d.dest_hash", n);
        if (storageGetStr(k, "") == peer) return true;
    }
    return false;
}

/* A contact's name: its nick, its announced name, else what the open account
 * knows it as. */
std::string recName(const CRec& c) {
    if (!c.nick.empty()) return printable(c.nick, true);
    if (!c.name.empty()) return printable(c.name, true);
    return peerName(c.peer);
}

/* The group's membership as the open account last heard it from the group
 * (`contacts.<group>.members`, lines "32hex|name"), owner included. */
std::vector<std::pair<std::string, std::string>> groupMembers(const std::string& group) {
    std::vector<std::pair<std::string, std::string>> out;
    if (g_id < 0) return out;
    char k[104];
    snprintf(k, sizeof k, "s.lxmf.id.%d.contacts.%s.members", g_id, group.c_str());
    std::string txt = storageGetStr(k, "");
    size_t at = 0;
    while (at < txt.size()) {
        size_t nl = txt.find('\n', at);
        std::string line = txt.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        size_t bar = line.find('|');
        if (bar == 32) out.emplace_back(line.substr(0, 32), line.substr(33));
        if (nl == std::string::npos) break;
        at = nl + 1;
    }
    return out;
}

/* The open account's own address. */
std::string myDest() {
    char k[40];
    snprintf(k, sizeof k, "lxmf.id.%d.dest_hash", g_id);
    return storageGetStr(k, "");
}

lv_obj_t* s_members  = nullptr;         /* the member list on a group's info page
                                           (child of s_info) */
int       g_infoGroup = -1;             /* the group slot that page administers, -1 = none:
                                           the list is then the read-only one the group
                                           reported */

/* (Re)draw the member list. The owner's is the group slot's own directory, with
 * the control that removes each member; a member's is what the group last
 * reported, read-only. The open account reads "You" in both. Redrawn on every
 * change to whichever it came from. */
void fillMembers() {
    if (!s_members) return;
    lv_obj_clean(s_members);
    std::string me = myDest();
    if (g_infoGroup < 0) {
        auto ms = groupMembers(g_infoPeer);
        if (ms.empty())
            mkLabel(s_members, "Not heard from the group yet.", lv_color_hex(0x8a93a0));
        for (auto& p : ms) {
            lv_obj_t* nm = mkLabel(s_members, p.first == me ? std::string("You")
                                                            : printable(p.second, true),
                                   lv_color_hex(0xc8d8c8));
            lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
            lv_obj_set_width(nm, lv_pct(100));
        }
        return;
    }
    for (auto& c : scanContacts(g_infoGroup)) {
        if (!c.member) continue;
        lv_obj_t* row = lv_obj_create(s_members);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* nm = mkLabel(row, c.peer == me ? std::string("You") : recName(c),
                               lv_color_hex(0xc8d8c8));
        lv_obj_set_flex_grow(nm, 1);
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        if (c.peer == me) continue;
        lv_obj_t* x = lv_button_create(row);
        lv_obj_remove_style_all(x);
        lv_obj_set_size(x, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(x, lv_color_hex(0x5a2a2a), 0);
        lv_obj_set_style_bg_opa(x, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(x, 4, 0);
        lv_obj_set_style_pad_ver(x, 1, 0);
        lv_obj_set_style_pad_hor(x, 8, 0);
        mkLabel(x, LV_SYMBOL_CLOSE, lv_color_white());
        bindPeer(x, [](lv_event_t* e) {
            auto* p = (std::string*)lv_event_get_user_data(e);
            if (!p || g_infoGroup < 0) return;
            char ck[48];
            snprintf(ck, sizeof ck, "lxmf.id.%d.cmd.member_del", g_infoGroup);
            storageSet(ck, p->c_str());
        }, c.peer);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), x);
    }
}

void closeInfo() {
    if (s_info) lv_obj_delete(s_info);   /* s_confirm + s_pingLbl are children — die with it */
    s_info = nullptr;
    s_confirm = nullptr;
    s_pingLbl = nullptr;
    s_members = nullptr;
    g_infoGroup = -1;
    g_infoPeer.clear();
}

void closeConfirm() {
    if (s_confirm) lv_obj_delete(s_confirm);
    s_confirm = nullptr;
}

void infoBack() {
    bool fromThread = g_infoFromThread;
    closeInfo();
    if (fromThread && s_thread && !g_curPeer.empty()) {
        lv_obj_remove_flag(s_thread, LV_OBJ_FLAG_HIDDEN);
        rebuildThread();          /* pick up anything that arrived while covered */
        composeReflectUp();
        deferFocus(s_compose);
    } else {
        showContacts();           /* refreshes announces + rebuilds the rows */
    }
}

/* What the info page's Delete offers. `age` < 0 is the whole conversation and
 * the contact with it (cmd.delete); otherwise cmd.prune, which keeps the
 * contact: 0 = every message, else messages older than that many seconds. */
struct DelOpt { const char* label; const char* what; long age; };
const DelOpt kDelOpts[] = {
    { "Delete conversation and contact info", "",       -1 },
    { "Delete messages only",                 "",        0 },
    { "",                              "1 day",      86400 },
    { "",                              "3 days",   3*86400 },
    { "",                              "1 week",   7*86400 },
    { "",                              "1 month", 30*86400 },
};
const intptr_t DEL_FIRST_AGE = 2;       /* kDelOpts from here on are the by-age ones */
intptr_t g_delAgeIx = DEL_FIRST_AGE;    /* the age the dropdown shows */

void onConfirmDelete(lv_event_t* e) {
    const DelOpt& o = kDelOpts[(intptr_t)lv_event_get_user_data(e)];
    if (g_id >= 0 && !g_infoPeer.empty()) {
        char k[48];
        if (o.age < 0) {
            /* Whole-conversation delete: lxmf wipes the msgs + contact subtree;
             * the storage change rebuilds the list without this peer. */
            snprintf(k, sizeof k, "lxmf.id.%d.cmd.delete", g_id);
            storageSet(k, g_infoPeer.c_str());
        } else {
            snprintf(k, sizeof k, "lxmf.id.%d.cmd.prune", g_id);
            storageSet(k, (g_infoPeer + "/" + std::to_string(o.age)).c_str());
        }
    }
    if (o.age < 0) {
        closeInfo();
        showContacts();           /* the conversation is gone from either origin */
    } else {
        infoBack();               /* the contact stays; back to whatever opened us */
    }
}

lv_obj_t* confirmButton(lv_obj_t* parent, const char* text, lv_color_t bg) {
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_flex_grow(b, 1);
    lv_obj_set_height(b, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 4, 0);
    lv_obj_set_style_pad_ver(b, 4, 0);
    lv_obj_t* l = mkLabel(b, text, lv_color_white());
    lv_obj_center(l);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), b);
    return b;
}

/* The scrim + centred box both delete dialogs sit in, as s_confirm. The box
 * scrolls if the content outgrows the screen. */
lv_obj_t* confirmBox() {
    /* Full-page scrim absorbing taps outside the box. */
    s_confirm = lv_obj_create(s_info);
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_size(s_confirm, lv_pct(100), lv_pct(100));
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_FLOATING);   /* opt out of the page's column flow */
    lv_obj_set_style_bg_color(s_confirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_50, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, lv_pct(80));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 6, 0);
    lv_obj_set_style_pad_all(box, 10, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 8, 0);
    lv_obj_set_style_max_height(box, lv_pct(95), 0);
    return box;
}

/* Second step: say exactly what goes, then Delete / Cancel. */
void showDeleteFinal(intptr_t opt) {
    closeConfirm();
    if (!s_info) return;
    const DelOpt& o = kDelOpts[opt];
    const std::string name = peerName(g_infoPeer);
    std::string text;
    if (o.age < 0)
        text = "Delete every message with " + name + " and the contact info?";
    else if (o.age == 0)
        text = "Delete every message with " + name + "? The contact stays.";
    else
        text = std::string("Delete messages with ") + name + " older than " + o.what
             + "? Newer messages and the contact stay.";
    text += " This cannot be undone.";

    lv_obj_t* box = confirmBox();
    lv_obj_t* msg = mkLabel(box, text, lv_color_white());
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, lv_pct(100));

    lv_obj_t* btns = lv_obj_create(box);
    lv_obj_remove_style_all(btns);
    lv_obj_set_width(btns, lv_pct(100));
    lv_obj_set_height(btns, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 8, 0);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* del = confirmButton(btns, "Delete", lv_color_hex(0x5a2a2a));
    lv_obj_add_event_cb(del, onConfirmDelete, LV_EVENT_CLICKED, (void*)opt);
    lv_obj_t* cnc = confirmButton(btns, "Cancel", lv_color_hex(0x2a313a));
    lv_obj_add_event_cb(cnc, [](lv_event_t*) { closeConfirm(); }, LV_EVENT_CLICKED, nullptr);
    deferFocus(cnc);   /* safe default under the cursor */
}

/* First step: what to delete. No option is preselected — focus sits on Cancel.
 * The by-age options need a wall clock to measure against, so they are only
 * offered once the device has the time. */
void showGroupDeleteConfirm(lv_event_t*);
void showGroupLeaveConfirm(lv_event_t*);

void showDeleteChoice(lv_event_t*) {
    if (!s_info || s_confirm) return;
    lv_obj_t* box = confirmBox();
    const bool timeOk = storageGetInt("sys.time.valid", 0) != 0;
    /* A group's first choice is what ending it means for this account: one it
     * is no longer in is deleted like any conversation; the owner deletes it
     * for everyone; a member leaves it (and waits, greyed, for the answer). */
    const bool grp = peerIsGroup(g_infoPeer);
    const int  gst = grp ? groupState(g_infoPeer) : GS_MEMBER;
    if (grp && gst < GS_LEFT) {
        bool owned = ownedGroupSlot(g_infoPeer) >= 0;
        lv_obj_t* b = lv_button_create(box);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x5a2a2a), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x3a414a), LV_STATE_DISABLED);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 4, 0);
        lv_obj_set_style_pad_ver(b, 4, 0);
        lv_obj_set_style_pad_hor(b, 8, 0);
        const char* lbl = owned ? "Delete group"
                        : gst == GS_LEAVING ? "Leaving…" : "Leave group";
        mkLabel(b, lbl, lv_color_white());
        if (!owned && gst == GS_LEAVING) lv_obj_add_state(b, LV_STATE_DISABLED);
        else lv_obj_add_event_cb(b, owned ? showGroupDeleteConfirm : showGroupLeaveConfirm,
                                 LV_EVENT_CLICKED, nullptr);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), b);
    }
    auto delButton = [](lv_obj_t* parent, const char* text, intptr_t opt) {
        lv_obj_t* b = lv_button_create(parent);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x5a2a2a), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 4, 0);
        lv_obj_set_style_pad_ver(b, 4, 0);
        lv_obj_set_style_pad_hor(b, 8, 0);
        lv_obj_t* l = mkLabel(b, text, lv_color_white());
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, lv_pct(100));
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            intptr_t o = (intptr_t)lv_event_get_user_data(e);
            showDeleteFinal(o < 0 ? g_delAgeIx : o);
        }, LV_EVENT_CLICKED, (void*)opt);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), b);
        return b;
    };
    /* The whole-conversation delete is a group's only once it has ended. */
    if (!(grp && gst < GS_LEFT))
        delButton(box, grp ? "Delete group" : kDelOpts[0].label, 0);
    delButton(box, kDelOpts[1].label, 1);
    if (timeOk) {
        /* By age: one button, the age picked beside it. */
        lv_obj_t* row = lv_obj_create(box);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* b = delButton(row, "Delete older than", -1);
        lv_obj_set_width(b, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_t* dd = lv_dropdown_create(row);
        lv_obj_set_width(dd, LV_SIZE_CONTENT);
        lv_obj_set_style_text_font(dd, kFont, 0);
        lv_obj_set_style_text_font(lv_dropdown_get_list(dd), kFont, 0);
        lv_obj_set_style_pad_ver(dd, 3, 0);
        std::string opts;
        for (intptr_t i = DEL_FIRST_AGE; i < (intptr_t)(sizeof kDelOpts / sizeof kDelOpts[0]); i++)
            opts += std::string(i == DEL_FIRST_AGE ? "" : "\n") + kDelOpts[i].what;
        lv_dropdown_set_options(dd, opts.c_str());
        lv_dropdown_set_selected(dd, (uint32_t)(g_delAgeIx - DEL_FIRST_AGE));
        lv_obj_add_event_cb(dd, [](lv_event_t* e) {
            g_delAgeIx = DEL_FIRST_AGE +
                (intptr_t)lv_dropdown_get_selected(static_cast<lv_obj_t*>(lv_event_get_target(e)));
        }, LV_EVENT_VALUE_CHANGED, nullptr);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), dd);
    }
    lv_obj_t* cnc = lv_button_create(box);
    lv_obj_remove_style_all(cnc);
    lv_obj_set_size(cnc, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(cnc, lv_color_hex(0x2a313a), 0);
    lv_obj_set_style_bg_opa(cnc, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(cnc, 4, 0);
    lv_obj_set_style_pad_ver(cnc, 4, 0);
    lv_obj_center(mkLabel(cnc, "Cancel", lv_color_white()));
    lv_obj_add_event_cb(cnc, [](lv_event_t*) { closeConfirm(); }, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), cnc);
    deferFocus(cnc);
}

/* The owner deleting the group, for everyone: every member is told, and the
 * group's slot then removes itself. Replaces the delete choice it came from. */
void showGroupDeleteConfirm(lv_event_t*) {
    closeConfirm();
    if (!s_info || ownedGroupSlot(g_infoPeer) < 0) return;
    lv_obj_t* box = confirmBox();
    lv_obj_t* msg = mkLabel(box, "Delete the group " + peerName(g_infoPeer) +
                                 " for everyone? Every member is told, and nobody can"
                                 " write to it again. This cannot be undone.",
                            lv_color_white());
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, lv_pct(100));

    lv_obj_t* btns = lv_obj_create(box);
    lv_obj_remove_style_all(btns);
    lv_obj_set_width(btns, lv_pct(100));
    lv_obj_set_height(btns, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 8, 0);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* del = confirmButton(btns, "Delete", lv_color_hex(0x5a2a2a));
    lv_obj_add_event_cb(del, [](lv_event_t*) {
        int g = ownedGroupSlot(g_infoPeer);
        if (g >= 0) storageSet("lxmf.cmd.group_delete", std::to_string(g).c_str());
        /* The conversation stays, now saying the group was deleted. */
        infoBack();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* cnc = confirmButton(btns, "Cancel", lv_color_hex(0x2a313a));
    lv_obj_add_event_cb(cnc, [](lv_event_t*) { closeConfirm(); }, LV_EVENT_CLICKED, nullptr);
    deferFocus(cnc);
}

/* A member leaving: the firmware tells the group ("/leave") and the contact
 * reads `leaving` until the group answers. */
void showGroupLeaveConfirm(lv_event_t*) {
    closeConfirm();
    if (!s_info || g_id < 0) return;
    lv_obj_t* box = confirmBox();
    lv_obj_t* msg = mkLabel(box, "Leave the group " + peerName(g_infoPeer) +
                                 "? You stop receiving its messages, and only its owner"
                                 " can add you back.", lv_color_white());
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, lv_pct(100));

    lv_obj_t* btns = lv_obj_create(box);
    lv_obj_remove_style_all(btns);
    lv_obj_set_width(btns, lv_pct(100));
    lv_obj_set_height(btns, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 8, 0);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* go = confirmButton(btns, "Leave", lv_color_hex(0x5a2a2a));
    lv_obj_add_event_cb(go, [](lv_event_t*) {
        if (g_id >= 0 && !g_infoPeer.empty()) {
            char k[48];
            snprintf(k, sizeof k, "lxmf.id.%d.cmd.group_leave", g_id);
            storageSet(k, g_infoPeer.c_str());
        }
        infoBack();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* cnc = confirmButton(btns, "Cancel", lv_color_hex(0x2a313a));
    lv_obj_add_event_cb(cnc, [](lv_event_t*) { closeConfirm(); }, LV_EVENT_CLICKED, nullptr);
    deferFocus(cnc);
}

/* ---- Ping (contact info page) ----
 * `lxmf.id.<n>.cmd.ping = <peer>` sends one probe packet and the firmware
 * publishes the round trip under lxmf.ping.<peer>.*, with the radio's path loss
 * to and from the peer beside it. The result sits inline under the button row
 * rather than in a popover: the button stays reachable, so re-measuring is one
 * press. */

/* Render the published record into the inline label. Called on open and on
 * every lxmf.ping.<peer> change, so `probing` becomes the measurement in place. */
void pingLabelUpdate() {
    if (!s_pingLbl || g_infoPeer.empty()) return;
    auto fld = [&](const char* f) {
        return storageGetStr(("lxmf.ping." + g_infoPeer + "." + f).c_str(), ""); };
    std::string st = fld("state");
    std::string text;
    if      (st.empty())      text = "";
    else if (st == "probing") text = "Probing...";
    else if (st == "path")    text = "Finding a path...";
    else if (st == "ok") {
        /* The round trip where something measured one, and otherwise how long
         * the answer took — a different fact, said differently. A probe that
         * had to find a path spends most of its wait there, and printing that
         * as the round trip reads as a catastrophic link rather than a cold
         * path table.
         * A link measures the round trip, not the path, so there is usually no
         * hop count to state — and "0 hops" would be a made-up number where
         * there is no answer. */
        std::string rtt = fld("rtt_ms"), hops = fld("hops");
        if (!rtt.empty() && rtt != "0") {
            text = rtt + " ms";
            if (!hops.empty() && hops != "0")
                text += ", " + hops + (hops == "1" ? " hop" : " hops");
        } else {
            text = "answered in " + fld("answer_ms") + " ms";
        }
    }
    else if (st == "no-proof") text = "Delivered, but no proof came back.";
    else if (st == "no-route") text = "No route to this contact.";
    else if (st == "timeout")  text = "No answer.";
    else if (st == "cancelled")text = "Probe cancelled.";
    else                       text = "Probe failed.";
    /* What the radio measured, in the same words the console uses — under
     * every outcome, not just a good one. It is a measurement of the LINK and
     * owes the probe nothing, and it is worth most where the probe came back
     * empty: nothing answered while the peer is being heard at −95 dBm is a
     * different fault from nothing answered by a peer never heard at all.
     * Absent only when no radio has heard this contact. */
    if (!st.empty() && st != "probing" && st != "path") {
        std::string link = lxmfPingLink(g_infoPeer, "\n");
        if (!link.empty()) text += (text.empty() ? "" : "\n") + link;
    }
    lv_label_set_text(s_pingLbl, text.c_str());
}

void onPingClick(lv_event_t*) {
    if (g_id < 0 || g_infoPeer.empty()) return;
    char k[48];
    snprintf(k, sizeof k, "lxmf.id.%d.cmd.ping", g_id);
    storageSet(k, g_infoPeer.c_str());
    if (s_pingLbl) lv_label_set_text(s_pingLbl, "Probing...");
}

/* A ping record changed — or the radio republished its measurements, which is
 * the other half of what this label says and arrives on its own 15 s beat, well
 * after a probe has settled. Only the open info page cares, and the guard is
 * what keeps the measurement subscription from costing anything the rest of the
 * time. Registered on the lcd task so it may touch LVGL. */
void onPingChange(const char*, const char*) {
    if (s_info && s_pingLbl) pingLabelUpdate();
}

/* Contact-info "Propagation node" dropdown changed: write the selected node
 * (or the all-zero "none") to the contact record. The index→hash map rides
 * the widget as user data. */
void onInfoPnChanged(lv_event_t* e) {
    auto* vias = static_cast<std::vector<std::string>*>(lv_event_get_user_data(e));
    lv_obj_t* dd = static_cast<lv_obj_t*>(lv_event_get_target(e));
    uint32_t sel = lv_dropdown_get_selected(dd);
    if (!vias || sel >= vias->size() || g_id < 0 || g_infoPeer.empty()) return;
    const std::string& h = (*vias)[sel];
    std::string k = "s.lxmf.id." + std::to_string(g_id) + ".contacts." + g_infoPeer + ".pn";
    storageSet(k.c_str(), h.empty() ? "00000000000000000000000000000000" : h.c_str());
}
void onInfoPnDelete(lv_event_t* e) {
    delete static_cast<std::vector<std::string>*>(lv_event_get_user_data(e));
}

void showInfo(const std::string& peer) {
    refreshFont();
    g_infoFromThread = s_thread && !lv_obj_has_flag(s_thread, LV_OBJ_FLAG_HIDDEN);
    if (s_thread)   lv_obj_add_flag(s_thread,   LV_OBJ_FLAG_HIDDEN);
    if (s_contacts) lv_obj_add_flag(s_contacts, LV_OBJ_FLAG_HIDDEN);
    if (s_info) closeInfo();      /* rebuilt fresh per open — content is static */
    g_infoPeer = peer;

    s_info = lv_obj_create(s_layer);
    lv_obj_remove_style_all(s_info);
    lv_obj_set_size(s_info, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_info, lv_color_hex(0x10141a), 0);
    lv_obj_set_style_bg_opa(s_info, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(s_info, LV_FLEX_FLOW_COLUMN);

    /* Header: back chevron + peer name (same bar as the thread's). */
    lv_obj_t* hdr = lv_obj_create(s_info);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, lv_pct(100), HDR_H);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x222b38), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);

    lv_obj_t* back = mkLabel(hdr, LV_SYMBOL_LEFT, lv_color_white());
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(back, 12);
    lv_obj_add_event_cb(back, [](lv_event_t*) { infoBack(); }, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), back);

    lv_obj_t* title = mkLabel(hdr, peerName(peer), lv_color_white());
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 28, 0);

    /* Body: scrollable column. */
    lv_obj_t* body = lv_obj_create(s_info);
    lv_obj_remove_style_all(body);
    lv_obj_set_width(body, lv_pct(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(body, 8, 0);
    lv_obj_set_style_pad_ver(body, 6, 0);
    lv_obj_set_style_pad_row(body, 4, 0);

    /* Action row, above everything else: each button is its own text's width,
     * so they read as a row of verbs rather than a stack of choices. The Ping
     * result lands in the label directly beneath, leaving the button pressable
     * for a re-measure. */
    lv_obj_t* acts = lv_obj_create(body);
    lv_obj_remove_style_all(acts);
    lv_obj_set_width(acts, lv_pct(100));
    lv_obj_set_height(acts, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(acts, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(acts, 8, 0);
    lv_obj_remove_flag(acts, LV_OBJ_FLAG_SCROLLABLE);

    auto actButton = [&](const char* text, lv_color_t bg, lv_event_cb_t cb) {
        lv_obj_t* b = lv_button_create(acts);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(b, bg, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 4, 0);
        lv_obj_set_style_pad_ver(b, 4, 0);
        lv_obj_set_style_pad_hor(b, 10, 0);
        mkLabel(b, text, lv_color_white());
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), b);
        return b;
    };
    /* A group is reached through whoever hosts it, so there is no one radio
     * peer to probe and no propagation node of its own to name. */
    const int  gslot = ownedGroupSlot(peer);
    const bool isGrp = gslot >= 0 || peerIsGroup(peer);
    actButton("Delete", lv_color_hex(0x5a2a2a), showDeleteChoice);
    /* Ping is live at every moment — it always has something to answer with,
     * the radio's own reading if nothing else — so it carries the blue every
     * other actionable control here carries. A neutral slate is this UI's
     * dismiss colour and reads as a disabled control beside a coloured verb. */
    if (!isGrp) actButton("Ping", lv_color_hex(0x2563a0), onPingClick);

    s_pingLbl = mkLabel(body, "", lv_color_hex(0xc8d8c8));
    lv_label_set_long_mode(s_pingLbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_pingLbl, lv_pct(100));
    pingLabelUpdate();      /* a previous probe's result is still worth showing */

    mkLabel(body, "Destination hash", lv_color_hex(0x8a93a0));
    lv_obj_t* hash = mkLabel(body, groupHash(peer), lv_color_hex(0xc8d8c8));
    lv_label_set_long_mode(hash, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(hash, lv_pct(100));

    long la = lastAnnounce(peer);
    if (la > 0)
        mkLabel(body, "Heard on the mesh " + relAge(nowMonoS() - la) + " ago",
                lv_color_hex(0x8a93a0));

    const int gst = isGrp ? groupState(peer) : GS_MEMBER;
    if (isGrp && (gslot >= 0 ? gst != GS_DELETED : gst < GS_LEFT)) {
        /* Who is in the group. The owner's list is the group's own and carries
         * adding and removing people (deleting it for everyone is the Delete
         * button's first choice); a member's is what the group last reported,
         * with a way to ask again. */
        g_infoGroup = gslot;
        mkLabel(body, "Members", lv_color_hex(0x8a93a0));
        s_members = lv_obj_create(body);
        lv_obj_remove_style_all(s_members);
        lv_obj_set_width(s_members, lv_pct(100));
        lv_obj_set_height(s_members, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(s_members, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(s_members, 2, 0);
        lv_obj_remove_flag(s_members, LV_OBJ_FLAG_SCROLLABLE);
        fillMembers();

        lv_obj_t* gacts = lv_obj_create(body);
        lv_obj_remove_style_all(gacts);
        lv_obj_set_width(gacts, lv_pct(100));
        lv_obj_set_height(gacts, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(gacts, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(gacts, 8, 0);
        lv_obj_remove_flag(gacts, LV_OBJ_FLAG_SCROLLABLE);
        acts = gacts;   /* actButton builds into the row `acts` names */
        if (gslot >= 0)
            actButton("Add member", lv_color_hex(0x2563a0), [](lv_event_t*) {
                if (g_infoGroup >= 0) showGroupPage(g_infoGroup, g_infoPeer);
            });
        else
            actButton("Refresh", lv_color_hex(0x2563a0), [](lv_event_t*) {
                if (g_id < 0 || g_infoPeer.empty()) return;
                char k[48];
                snprintf(k, sizeof k, "lxmf.id.%d.cmd.group_members", g_id);
                storageSet(k, g_infoPeer.c_str());
            });
    }
    if (isGrp) { deferFocus(back); return; }

    /* Disappearing messages: a change is sent to the peer as an empty message
     * carrying the new value, and every message after carries it too. */
    mkLabel(body, "Disappearing messages", lv_color_hex(0x8a93a0));
    lv_obj_t* sdd = lv_dropdown_create(body);
    lv_obj_set_width(sdd, lv_pct(100));
    lv_obj_set_style_text_font(sdd, kFont, 0);
    lv_obj_set_style_text_font(lv_dropdown_get_list(sdd), kFont, 0);
    auto* sdv = new std::vector<uint32_t>;
    uint32_t sdCur = g_id < 0 ? 0 :
        (uint32_t)storageGetInt(("s.lxmf.id." + std::to_string(g_id) +
                                 ".contacts." + peer + ".self_destruct").c_str(), 0);
    std::string sdOpts;
    int sdSel = -1;
    auto sdAdd = [&](uint32_t s) {
        std::string l = s ? lxmfSelfDestructLabel(s) : std::string("Off");
        sdOpts += (sdOpts.empty() ? "" : "\n") + l;
        if (s == sdCur) sdSel = (int)sdv->size();
        sdv->push_back(s);
    };
    for (uint32_t s : LXMF_SELF_DESTRUCT_CHOICES) sdAdd(s);
    if (sdSel < 0) sdAdd(sdCur);                    /* a value the peer chose, not offered here */
    lv_dropdown_set_options(sdd, sdOpts.c_str());
    lv_dropdown_set_selected(sdd, sdSel);
    lv_obj_add_event_cb(sdd, [](lv_event_t* e) {
        auto* v = static_cast<std::vector<uint32_t>*>(lv_event_get_user_data(e));
        uint32_t sel = lv_dropdown_get_selected(static_cast<lv_obj_t*>(lv_event_get_target(e)));
        if (!v || sel >= v->size() || g_id < 0 || g_infoPeer.empty()) return;
        char k[48];
        snprintf(k, sizeof k, "lxmf.id.%d.cmd.self_destruct", g_id);
        storageSet(k, (g_infoPeer + "/" + std::to_string((*v)[sel])).c_str());
    }, LV_EVENT_VALUE_CHANGED, sdv);
    lv_obj_add_event_cb(sdd, [](lv_event_t* e) {
        delete static_cast<std::vector<uint32_t>*>(lv_event_get_user_data(e));
    }, LV_EVENT_DELETE, sdv);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), sdd);

    /* Per-contact propagation node — offered as the second option of the
     * resend dialog for this contact's messages. Options: none, the
     * configured node list, plus the current value when it isn't ours. */
    mkLabel(body, "Propagation node", lv_color_hex(0x8a93a0));
    lv_obj_t* dd = lv_dropdown_create(body);
    lv_obj_set_width(dd, lv_pct(100));
    lv_obj_set_style_text_font(dd, kFont, 0);
    lv_obj_set_style_text_font(lv_dropdown_get_list(dd), kFont, 0);
    auto* vias = new std::vector<std::string>;      /* index → hash ('' = none) */
    vias->push_back("");
    std::string opts = "None";
    std::string cur = g_id < 0 ? "" :
        storageGetStr(("s.lxmf.id." + std::to_string(g_id) +
                       ".contacts." + peer + ".pn").c_str(), "");
    if (cur.find_first_not_of('0') == std::string::npos) cur.clear();
    int sel = 0;
    for (auto& e : pnList()) {
        vias->push_back(e.hash);
        opts += "\n" + pnLabel(e);
        if (e.hash == cur) sel = (int)vias->size() - 1;
    }
    if (!cur.empty() && sel == 0) {                 /* set to a node not in our list */
        vias->push_back(cur);
        opts += "\n" + cur.substr(0, 8) + "..";
        sel = (int)vias->size() - 1;
    }
    lv_dropdown_set_options(dd, opts.c_str());
    lv_dropdown_set_selected(dd, sel);
    lv_obj_add_event_cb(dd, onInfoPnChanged, LV_EVENT_VALUE_CHANGED, vias);
    lv_obj_add_event_cb(dd, onInfoPnDelete,  LV_EVENT_DELETE, vias);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), dd);

    deferFocus(back);
}

/* Each clickable list row carries its own peer string as event user-data (freed
 * with the widget), so a row can be reused / moved during a reconcile without a
 * shared index vector going stale. */
void onRowDeletePeer(lv_event_t* e) {
    delete static_cast<std::string*>(lv_event_get_user_data(e));
}
void bindPeer(lv_obj_t* o, lv_event_cb_t cb, const std::string& peer) {
    auto* p = new std::string(peer);
    lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, p);
    lv_obj_add_event_cb(o, onRowDeletePeer, LV_EVENT_DELETE, p);
}

/* ---- per-message detail page (long-press a bubble) ---- */

/* A grey field label + a wrapped white value beneath it, in the detail body. */
void detailRow(lv_obj_t* body, const char* k, const std::string& v) {
    mkLabel(body, k, lv_color_hex(0x8a93a0));
    lv_obj_t* val = mkLabel(body, v.empty() ? "\xE2\x80\x94" : v, lv_color_hex(0xe0e0e0));  /* — */
    lv_label_set_long_mode(val, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(val, lv_pct(100));
}

/* ---- resend dialog (message detail page, outbound messages) ----
 * A scrim + box over the detail page: a dropdown ordered [Directly,
 * contact's node (when set), our nodes], default Directly, plus
 * Resend/Cancel. Confirming writes the cmd.send sentinel — with a
 * "/pn:<hash>" via segment for a propagation-node resend — and returns
 * to the thread, where the status updates live. */
lv_obj_t* s_resendDlg = nullptr;            /* child of s_msgDetail */
lv_obj_t* s_resendDd  = nullptr;
std::string g_resendKey;                    /* message key the dialog acts on */
std::vector<std::string> g_resendVias;      /* dropdown index → via ('' = direct) */

void closeResendDlg() {
    if (s_resendDlg) lv_obj_delete(s_resendDlg);
    s_resendDlg = nullptr;
    s_resendDd = nullptr;
}

void msgDetailBack();   /* fwd */

void onResendGo(lv_event_t*) {
    uint32_t sel = s_resendDd ? lv_dropdown_get_selected(s_resendDd) : 0;
    std::string via = sel < g_resendVias.size() ? g_resendVias[sel] : "";
    closeResendDlg();
    if (g_id < 0 || g_curPeer.empty() || g_resendKey.empty()) return;
    char k[48];
    snprintf(k, sizeof k, "lxmf.id.%d.cmd.send", g_id);
    std::string v = g_curPeer + "/" + g_resendKey;
    if (!via.empty()) v += "/pn:" + via;
    storageSet(k, v.c_str());
    msgDetailBack();                        /* thread shows the live status */
}

void showResendDialog(lv_event_t*) {
    if (!s_msgDetail || s_resendDlg || g_id < 0 || g_curPeer.empty()) return;

    /* Full-page scrim absorbing taps outside the box. */
    s_resendDlg = lv_obj_create(s_msgDetail);
    lv_obj_remove_style_all(s_resendDlg);
    lv_obj_set_size(s_resendDlg, lv_pct(100), lv_pct(100));
    lv_obj_add_flag(s_resendDlg, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_style_bg_color(s_resendDlg, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_resendDlg, LV_OPA_50, 0);
    lv_obj_add_flag(s_resendDlg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_resendDlg, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* box = lv_obj_create(s_resendDlg);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, lv_pct(85));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 6, 0);
    lv_obj_set_style_pad_all(box, 10, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 8, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    mkLabel(box, "Resend message", lv_color_white());

    /* [Directly] first; the contact's node second when set; our nodes after. */
    g_resendVias.clear();
    g_resendVias.push_back("");
    std::string opts = "Directly";
    std::string cpn = storageGetStr(("s.lxmf.id." + std::to_string(g_id) +
                                     ".contacts." + g_curPeer + ".pn").c_str(), "");
    if (cpn.find_first_not_of('0') == std::string::npos) cpn.clear();
    if (!cpn.empty()) {
        std::string label = cpn.substr(0, 8) + "..";
        for (auto& e : pnList()) if (e.hash == cpn) { label = pnLabel(e); break; }
        g_resendVias.push_back(cpn);
        opts += "\nContact node: " + label;
    }
    for (auto& e : pnList()) {
        if (e.hash == cpn) continue;
        g_resendVias.push_back(e.hash);
        opts += "\nNode: " + pnLabel(e);
    }

    s_resendDd = lv_dropdown_create(box);
    lv_obj_set_width(s_resendDd, lv_pct(100));
    lv_obj_set_style_text_font(s_resendDd, kFont, 0);
    lv_obj_set_style_text_font(lv_dropdown_get_list(s_resendDd), kFont, 0);
    lv_dropdown_set_options(s_resendDd, opts.c_str());
    lv_dropdown_set_selected(s_resendDd, 0);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_resendDd);

    lv_obj_t* btns = lv_obj_create(box);
    lv_obj_remove_style_all(btns);
    lv_obj_set_width(btns, lv_pct(100));
    lv_obj_set_height(btns, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 8, 0);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* go = confirmButton(btns, "Resend", lv_color_hex(0x2a4a35));
    lv_obj_add_event_cb(go, onResendGo, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* cnc = confirmButton(btns, "Cancel", lv_color_hex(0x2a313a));
    lv_obj_add_event_cb(cnc, [](lv_event_t*) { closeResendDlg(); }, LV_EVENT_CLICKED, nullptr);
    deferFocus(go);
}

/* ---- who got a group message (message detail page) ----
 * Opening the page asks the group (cmd.group_info); its answer lands on the
 * record as group_receipts ("hex6:status,…" — the head of each recipient's
 * address and the status of the group's copy to them), and group_receipts_ts
 * moves each time one does. Until it moves the page says it is asking. */
lv_obj_t*   s_rcptBox = nullptr;        /* the receipts list (child of s_msgDetail) */
std::string g_rcptBase;                 /* the record's storage path */
std::string g_rcptGroup;                /* the group it was sent in */
int         g_rcptAskedTs = 0;          /* group_receipts_ts when the question went out */

void fillReceipts() {
    if (!s_rcptBox) return;
    lv_obj_clean(s_rcptBox);
    int ts = storageGetInt((g_rcptBase + ".group_receipts_ts").c_str(), 0);
    if (ts == g_rcptAskedTs) {
        lv_obj_t* row = lv_obj_create(s_rcptBox);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* sp = lv_spinner_create(row);
        int px = lv_font_get_line_height(kFont);
        lv_obj_set_size(sp, px, px);
        lv_obj_set_style_arc_width(sp, 2, LV_PART_MAIN);
        lv_obj_set_style_arc_width(sp, 2, LV_PART_INDICATOR);
        mkLabel(row, "Asking the group…", lv_color_hex(0x8a93a0));
        return;
    }
    auto members = groupMembers(g_rcptGroup);
    std::string me = myDest();
    std::string txt = storageGetStr((g_rcptBase + ".group_receipts").c_str(), "");
    size_t at = 0;
    int rows = 0;
    while (at < txt.size()) {
        size_t c = txt.find(',', at);
        std::string item = txt.substr(at, c == std::string::npos ? std::string::npos : c - at);
        at = c == std::string::npos ? txt.size() : c + 1;
        size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        std::string pfx = item.substr(0, colon);
        uint8_t st = (uint8_t)atoi(item.c_str() + colon + 1);
        std::string name = pfx;
        if (!me.empty() && me.compare(0, pfx.size(), pfx) == 0) name = "You";
        else for (auto& p : members)
            if (p.first.compare(0, pfx.size(), pfx) == 0) { name = printable(p.second, true); break; }

        lv_obj_t* row = lv_obj_create(s_rcptBox);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* nm = mkLabel(row, name, lv_color_hex(0xc8d8c8));
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(nm, 1);
        /* The status in the words and glyphs a bubble uses: the same meta row,
         * for an outbound record at that status (a verdict short of delivery is
         * a give-up). */
        lv_obj_t* meta = lv_obj_create(row);
        lv_obj_remove_style_all(meta);
        lv_obj_set_size(meta, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(meta, 4, 0);
        lv_obj_remove_flag(meta, LV_OBJ_FLAG_SCROLLABLE);
        Msg fake;
        fake.in = false;
        fake.status = st;
        fake.tries = (lxmfStatusIsVerdict(st) && st != LXMF_ST_DELIVERED &&
                      st != LXMF_ST_OUR_PROXY_DELIVERED) ? LXMF_TRIES_GAVEUP : 0;
        fillMeta(meta, fake);
        rows++;
    }
    if (!rows) mkLabel(s_rcptBox, "The group has no record of anyone it sent this to.", lv_color_hex(0x8a93a0));
}

void closeMsgDetail() {
    if (s_msgDetail) lv_obj_delete(s_msgDetail);   /* s_resendDlg is a child — dies with it */
    s_msgDetail = nullptr;
    s_resendDlg = nullptr;
    s_resendDd = nullptr;
    s_rcptBox = nullptr;
}

void msgDetailBack() {
    closeMsgDetail();
    if (s_thread && !g_curPeer.empty()) {
        lv_obj_remove_flag(s_thread, LV_OBJ_FLAG_HIDDEN);
        rebuildThread();
        composeReflectUp();
        deferFocus(s_compose);
    }
}

void showMsgDetail(const std::string& mkey) {
    if (g_id < 0 || g_curPeer.empty()) return;
    refreshFont();
    if (s_msgDetail) closeMsgDetail();
    if (s_thread) lv_obj_add_flag(s_thread, LV_OBJ_FLAG_HIDDEN);

    /* Point-read the record's leaves. */
    std::string base = g_msgsPrefix + "." + g_curPeer + "." + mkey;
    auto rd = [&](const char* f) { return storageGetStr((base + "." + f).c_str(), ""); };
    bool        in      = rd("dir") == "in";
    int         status  = storageGetInt((base + ".status").c_str(), 0);
    int         tries   = storageGetInt((base + ".tries").c_str(), 0);
    long        ts      = atol(rd("ts").c_str());
    std::string title   = rd("title");
    std::string content = rd("content");
    std::string method  = rd("method");
    bool        readf   = storageGetInt((base + ".read").c_str(), 0) != 0;
    std::string reply   = rd("reply_to");
    std::string quote  = rd("reply_quote");
    std::string mid     = rd("message_id");
    std::string gfrom   = rd("group_from");
    const bool inGroup  = peerIsGroup(g_curPeer);
    const bool notice   = in && hexSet(gfrom) && gfrom == g_curPeer;

    s_msgDetail = lv_obj_create(s_layer);
    lv_obj_remove_style_all(s_msgDetail);
    lv_obj_set_size(s_msgDetail, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_msgDetail, lv_color_hex(0x10141a), 0);
    lv_obj_set_style_bg_opa(s_msgDetail, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(s_msgDetail, LV_FLEX_FLOW_COLUMN);

    lv_obj_t* hdr = lv_obj_create(s_msgDetail);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, lv_pct(100), HDR_H);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x222b38), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_t* back = mkLabel(hdr, LV_SYMBOL_LEFT, lv_color_white());
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(back, 12);
    lv_obj_add_event_cb(back, [](lv_event_t*) { msgDetailBack(); }, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), back);
    lv_obj_t* htitle = mkLabel(hdr, in ? "Incoming message" : "Outgoing message", lv_color_white());
    lv_obj_align(htitle, LV_ALIGN_LEFT_MID, 28, 0);

    lv_obj_t* body = lv_obj_create(s_msgDetail);
    lv_obj_remove_style_all(body);
    lv_obj_set_width(body, lv_pct(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(body, 8, 0);
    lv_obj_set_style_pad_ver(body, 6, 0);
    lv_obj_set_style_pad_row(body, 3, 0);

    detailRow(body, "Status", lxmfStatusName((uint8_t)status));
    if (ts > 0) {
        char tb[64] = "";
        time_t tt = ts; struct tm tmv{}; localtime_r(&tt, &tmv);
        strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S", &tmv);
        detailRow(body, "Time", tb);
    }
    if (!in) {
        detailRow(body, "Method", method.empty() ? "auto" : method);
        detailRow(body, "Attempts", tries == LXMF_TRIES_GAVEUP ? "gave up" : std::to_string(tries));
    } else {
        detailRow(body, "Read", readf ? "yes" : "no");
    }
    detailRow(body, "Message ID", mid.empty() ? "" : groupHash(mid));
    if (hexSet(reply)) detailRow(body, "In reply to", groupHash(reply));
    /* The fragment as it arrived, whether or not it is one this device can find
     * in the message it names — the detail page is where a quote that the
     * conversation refuses to draw can still be looked at. */
    if (!quote.empty()) detailRow(body, "Quoting", quote);
    if (!title.empty()) detailRow(body, "Title", title);
    detailRow(body, "Content", content);

    if (inGroup && !notice) {
        /* Who the group delivered this to — asked afresh on every open. */
        g_rcptBase     = base;
        g_rcptGroup    = g_curPeer;
        g_rcptAskedTs  = storageGetInt((base + ".group_receipts_ts").c_str(), 0);
        char k[48];
        snprintf(k, sizeof k, "lxmf.id.%d.cmd.group_info", g_id);
        storageSet(k, (g_curPeer + "/" + mkey).c_str());
        lv_obj_t* hd = mkLabel(body, "Delivered by the group to", lv_color_hex(0x8a93a0));
        lv_obj_set_style_margin_top(hd, 6, 0);
        s_rcptBox = lv_obj_create(body);
        lv_obj_remove_style_all(s_rcptBox);
        lv_obj_set_size(s_rcptBox, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(s_rcptBox, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(s_rcptBox, 2, 0);
        lv_obj_remove_flag(s_rcptBox, LV_OBJ_FLAG_SCROLLABLE);
        fillReceipts();

        /* Another member wrote it: talking to them directly is one press. */
        if (in && groupFromKnown(gfrom) && gfrom != g_curPeer) {
            Msg probe; probe.in = true; probe.peer = g_curPeer;
            probe.group_from = gfrom; probe.content = content;
            std::string body2;
            std::string who = groupSenderName(probe, splitGroupPrefix(content, body2));
            lv_obj_t* dm = lv_button_create(body);
            lv_obj_remove_style_all(dm);
            lv_obj_set_width(dm, lv_pct(100));
            lv_obj_set_height(dm, LV_SIZE_CONTENT);
            lv_obj_set_style_bg_color(dm, lv_color_hex(0x2563a0), 0);
            lv_obj_set_style_bg_opa(dm, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(dm, 4, 0);
            lv_obj_set_style_pad_ver(dm, 4, 0);
            lv_obj_set_style_margin_top(dm, 10, 0);
            lv_obj_center(mkLabel(dm, "Message " + who, lv_color_white()));
            bindPeer(dm, [](lv_event_t* e) {
                auto* p = (std::string*)lv_event_get_user_data(e);
                if (!p) return;
                std::string peer = *p;     /* the widget (and *p) go with the page */
                closeMsgDetail();
                openThread(peer);
            }, gfrom);
            if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), dm);
        }
    }

    if (!in) {
        /* Resend — directly or through a propagation node (dialog). */
        g_resendKey = mkey;
        lv_obj_t* rs = lv_button_create(body);
        lv_obj_remove_style_all(rs);
        lv_obj_set_width(rs, lv_pct(100));
        lv_obj_set_height(rs, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(rs, lv_color_hex(0x2a4a35), 0);
        lv_obj_set_style_bg_opa(rs, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(rs, 4, 0);
        lv_obj_set_style_pad_ver(rs, 4, 0);
        lv_obj_set_style_margin_top(rs, 10, 0);
        lv_obj_center(mkLabel(rs, "Resend...", lv_color_white()));
        lv_obj_add_event_cb(rs, showResendDialog, LV_EVENT_CLICKED, nullptr);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), rs);
    }

    deferFocus(back);
}

/* Long press: select the word under the finger, if it landed on the message's
 * own text, and put the actions over the bubble. */
void onMsgLongPress(lv_event_t* e) {
    auto* key = static_cast<std::string*>(lv_event_get_user_data(e));
    lv_obj_t* bub = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (!key || !bub) return;
    if (!selBegin(bub)) clearSelection();
    showMsgActions(*key, bub);
}

/* A drag after that press grows the selection rather than scrolling the thread
 * (which selBegin has switched off for the duration). */
void onMsgPressing(lv_event_t* e) {
    if (!g_selLabel) return;
    lv_obj_t* bub = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (!bub || lv_obj_get_parent(g_selLabel) != bub) return;
    selExtend();
}

/* A plain tap on a bubble is how the popup and the selection are dismissed —
 * the detail page is behind the (i) now, not behind every tap.
 *
 * SHORT_CLICKED, not CLICKED: LVGL sends CLICKED on the release that ENDS a
 * long press too, which would take the selection away the moment the finger
 * came off the word it had just selected. */
void onMsgClick(lv_event_t*) { dismissMsgActions(); }

void bindMsgDetail(lv_obj_t* o, const std::string& key) {
    auto* p = new std::string(key);
    lv_obj_add_event_cb(o, onMsgLongPress, LV_EVENT_LONG_PRESSED, p);
    lv_obj_add_event_cb(o, onMsgPressing, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(o, onMsgClick, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_add_event_cb(o, onRowDeletePeer, LV_EVENT_DELETE, p);   /* frees p */
}

/* Contact row circled-i tap: open the info page for that row's peer. */
void onContactInfo(lv_event_t* e) {
    showInfo(*static_cast<std::string*>(lv_event_get_user_data(e)));
}

/* Populate a row host (styled by the caller) with the two-line body + a
 * right-aligned age badge: [ name / one-line subtitle ]········[ age ].
 * `host` is turned into a flex row; the text stacks in a growing left column so
 * a long subtitle ellipsizes rather than shoving the badge off-screen. */
void fillPeerContent(lv_obj_t* host, const std::string& title, const std::string& sub,
                     const std::string& age, lv_color_t titleColor) {
    lv_obj_set_flex_flow(host, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(host, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t* col = lv_obj_create(host);
    lv_obj_remove_style_all(col);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_width(col, 0);                 /* grow from 0 so the badge keeps its space */
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 1, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    /* CRITICAL: a plain lv_obj is CLICKABLE by default, and this column covers
     * nearly the whole row — it was winning the hit-test over the row button, so
     * taps landed here (no handler, no bubbling) and silently died; only the few
     * uncovered padding pixels ever reached the row. Labels aren't clickable, so
     * lists that put labels straight on the button never hit this. Make the
     * column transparent to input so presses fall through to the row. */
    lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);

    mkLabel(col, title, titleColor);

    /* LONG_DOT ellipsizes only within the label's own size, so bound both:
     * full column width + exactly one line tall → a long subtitle is clipped to
     * a single "…"-terminated line instead of wrapping. */
    lv_obj_t* pv = mkLabel(col, sub, lv_color_hex(0x8a93a0));
    lv_label_set_long_mode(pv, LV_LABEL_LONG_DOT);
    lv_obj_set_width(pv, lv_pct(100));
    lv_obj_set_height(pv, lv_font_get_line_height(kFont));

    if (!age.empty()) {
        lv_obj_t* a = mkLabel(host, age, lv_color_hex(0x6a7280));
        lv_obj_set_style_pad_left(a, 4, 0);
    }
}

/* A plain tappable row (On-the-Mesh + the "message this address" affordance).
 * The peer travels on the widget (bindPeer) → onContactClick → openThread. */
lv_obj_t* buildPeerRow(lv_obj_t* list, const RowSpec& s) {
    lv_obj_t* row = lv_button_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 4, 0);
    lv_obj_set_style_pad_ver(row, 1, 0);
    lv_obj_set_style_pad_hor(row, 6, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    bindPeer(row, s.key == "\x01.new" ? onNewAddressClick : onContactClick, s.peer);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), row);

    fillPeerContent(row, s.title, s.sub, s.age, s.titleColor);
    return row;
}

/* ---- contact row: a plain tappable body + a fixed circled-i ----
 * The body is an ordinary button (opens the thread) — structurally identical to
 * the mesh rows, which tap reliably; the earlier swipe-to-delete foreground was
 * the one thing unique to this list and made taps miss, so it's gone. A small
 * circled-i sits at the right edge (no background) and opens the contact info
 * page, which holds the delete flow. */
lv_obj_t* buildContactRow(lv_obj_t* list, const RowSpec& s) {
    int lineH = lv_font_get_line_height(kFont);

    /* Tappable body — the same plain button the mesh tab uses (peer on the
     * widget via bindPeer → onContactClick → openThread). */
    lv_obj_t* row = lv_button_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 4, 0);
    lv_obj_set_style_pad_ver(row, 1, 0);
    lv_obj_set_style_pad_hor(row, 6, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    bindPeer(row, onContactClick, s.peer);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), row);

    /* A group leads its row with the group icon, with as much room after it as
     * the row's own padding leaves before it. */
    if (s.group) {
        lv_obj_t* gi = lv_image_create(row);
        lv_obj_remove_flag(gi, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_margin_right(gi, 6, 0);
        applyIcon(gi, "group", groupIconPx(), lv_color_hex(0xb9c9dd));
    }

    fillPeerContent(row, s.title, s.sub, s.age, s.titleColor);   /* row → flex: [icon][body][age] */

    /* Per-contact signal bars, shown when a radio has heard this peer (SUPE's
     * lora.<n>.meas.* holds a record for it). */
    int cbars = peerSignalBars(s.peer);
    if (cbars > 0) {
        lv_obj_t* sig = makeSignalBars(row);
        lv_obj_set_style_pad_left(sig, 4, 0);
        setSignalBars(sig, cbars);
    }

    /* Unread badge: a blue pill with the count, between the age and the info
     * button. Blue background per design; absent when there's nothing unread. */
    if (s.unread > 0) {
        lv_obj_t* badge = lv_obj_create(row);
        lv_obj_remove_style_all(badge);
        lv_obj_set_style_bg_color(badge, lv_color_hex(0x2563a0), 0);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_hor(badge, 6, 0);
        lv_obj_set_style_pad_ver(badge, 1, 0);
        lv_obj_set_width(badge, LV_SIZE_CONTENT);
        lv_obj_set_height(badge, LV_SIZE_CONTENT);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);
        int u = s.unread < 0 ? 0 : (s.unread > 999 ? 999 : s.unread);
        char cnt[8]; snprintf(cnt, sizeof cnt, "%d", u);
        lv_obj_center(mkLabel(badge, cnt, lv_color_white()));
    }

    /* Fixed circled-i at the right edge (grey, no background) → info page.
     * LVGL's symbol set has no info glyph, so it's a bordered-circle label. */
    lv_obj_t* info = lv_button_create(row);
    lv_obj_remove_style_all(info);
    lv_obj_set_size(info, lineH + 14, 2 * lineH);
    lv_obj_set_style_bg_opa(info, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(info, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* ic = mkLabel(info, "i", lv_color_hex(0x8a93a0));
    lv_obj_set_size(ic, lineH + 2, lineH + 2);
    lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(ic, 1, 0);
    lv_obj_set_style_radius(ic, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ic, 1, 0);
    lv_obj_set_style_border_color(ic, lv_color_hex(0x8a93a0), 0);
    lv_obj_center(ic);
    bindPeer(info, onContactInfo, s.peer);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), info);
    return row;
}

lv_obj_t* grpLabel(lv_obj_t* list, const char* t) {
    lv_obj_t* l = mkLabel(list, t, lv_color_hex(0x6a7280));
    lv_obj_set_style_pad_top(l, 3, 0);
    return l;
}

/* Realize one row spec into a widget appended to `list`. */
lv_obj_t* buildRow(lv_obj_t* list, const RowSpec& s) {
    switch (s.kind) {
        case RK_CONTACT: return buildContactRow(list, s);
        case RK_PEER:    return buildPeerRow(list, s);
        case RK_GROUP:   return grpLabel(list, s.title.c_str());
        case RK_EMPTY:   default: return mkLabel(list, s.title, lv_color_hex(0x8a93a0));
    }
}

/* Pack every live row into sequential child slots after the search box (child 0),
 * so a reused-but-reordered row lands at its new position without a rebuild. */
void reorderRows(lv_obj_t* list, std::vector<ListRow>& model) {
    int32_t idx = 1;
    for (auto& r : model) if (r.obj) lv_obj_move_to_index(r.obj, idx++);
}

void chunkTimerCb(lv_timer_t* t) {
    auto* job = static_cast<ChunkJob*>(lv_timer_get_user_data(t));
    int made = 0;
    bool pending = false;
    for (size_t i = 0; i < job->target.size(); i++) {
        if ((*job->model)[i].obj) continue;
        if (made < LIST_CHUNK) { (*job->model)[i].obj = buildRow(job->list, job->target[i]); made++; }
        else { pending = true; break; }
    }
    reorderRows(job->list, *job->model);
    if (pending) return;                         /* more next tick — the loop renders meanwhile */
    if (job->keepScroll && job->scrollY > 0) {
        lv_obj_update_layout(job->list);
        lv_obj_scroll_to_y(job->list, job->scrollY, LV_ANIM_OFF);
    }
    *job->slot = nullptr;
    lv_timer_delete(job->timer);
    delete job;
}

void cancelChunk(ChunkJob*& slot) {
    if (!slot) return;
    if (slot->timer) lv_timer_delete(slot->timer);
    delete slot;
    slot = nullptr;
}

/* Reconcile `model` (live rows) to `target` (desired rows): reuse unchanged keys,
 * recreate changed ones, build new ones, delete vanished ones, then reorder. A big
 * batch of fresh builds (first open / identity switch / cleared search) is created
 * LIST_CHUNK at a time off a timer so the LCD loop renders + services input between
 * chunks; incremental updates (a new message, a stage change) touch only their one
 * row and finish synchronously. */
void applyRows(lv_obj_t* list, std::vector<ListRow>& model,
               std::vector<RowSpec> target, bool keepScroll, ChunkJob*& slot) {
    cancelChunk(slot);   /* supersede any in-flight populate for this list */

    std::unordered_map<std::string, size_t> have;
    for (size_t i = 0; i < model.size(); i++)
        if (model[i].obj) have.emplace(model[i].key, i);   /* only rows that actually exist */
    std::vector<char> used(model.size(), 0);

    std::vector<ListRow> out;
    out.reserve(target.size());
    int creates = 0;
    for (auto& t : target) {
        lv_obj_t* obj = nullptr;
        auto it = have.find(t.key);
        if (it != have.end() && !used[it->second]) {
            used[it->second] = 1;
            ListRow& ex = model[it->second];
            if (ex.sig == t.sig) obj = ex.obj;                /* reuse untouched */
            else { lv_obj_delete(ex.obj); creates++; }         /* changed → recreate */
        } else {
            creates++;                                         /* new key → build */
        }
        out.push_back({ t.key, t.sig, obj });
    }
    for (size_t i = 0; i < model.size(); i++)
        if (!used[i] && model[i].obj) lv_obj_delete(model[i].obj);   /* vanished */

    model.swap(out);

    int32_t sy = keepScroll ? lv_obj_get_scroll_y(list) : 0;

    if (creates <= LIST_CHUNK) {
        for (size_t i = 0; i < model.size(); i++)
            if (!model[i].obj) model[i].obj = buildRow(list, target[i]);
        reorderRows(list, model);
        if (keepScroll && sy > 0) { lv_obj_update_layout(list); lv_obj_scroll_to_y(list, sy, LV_ANIM_OFF); }
        return;
    }

    /* Large populate: build the first chunk now, defer the rest to a repeating
     * timer that the LCD loop drains between renders. */
    int made = 0;
    for (size_t i = 0; i < model.size() && made < LIST_CHUNK; i++)
        if (!model[i].obj) { model[i].obj = buildRow(list, target[i]); made++; }
    reorderRows(list, model);

    slot = new ChunkJob{ list, &model, std::move(target), keepScroll, sy, nullptr, &slot };
    slot->timer = lv_timer_create(chunkTimerCb, 15, slot);
}

/* Decoration rows (New / footer / empty-state) have no peer, so they key off a
 * 0x01-prefixed sentinel — a control byte a 32-hex peer key can never contain. The
 * "\x01." separator keeps the byte out of the following escape (a bare "\x01e…"
 * would fold the 'e' into the hex escape). */
RowSpec groupSpec(const std::string& t) {
    RowSpec s; s.kind = RK_GROUP; s.key = "\x01.g." + t; s.sig = t; s.title = t; return s;
}
RowSpec emptySpec(const std::string& t) {
    RowSpec s; s.kind = RK_EMPTY; s.key = "\x01.e." + t; s.sig = t; s.title = t; return s;
}

/* Build both tabs' target row sets from the in-RAM stores and reconcile each list
 * to it. The reconcile touches only the rows that changed, so the common live
 * update (one new message / one announce) is one widget, not a wholesale rebuild;
 * a full populate is chunked (see applyRows). Each list keeps its scroll. */
void rebuildList(bool keepScroll) {
    if (!s_listC || !s_listM) return;
    refreshFont();
    reflectGroupButton();   /* follows whether an account is open */
    /* The mesh column reads g_anns; reload the (up to thousands) announce catalogue
     * only when it actually changed or has never been walked — a Contacts-only
     * change (a new message) no longer drags the whole catalogue through a sort.
     * refreshTimerCb clears g_refreshAnns after the rebuild it schedules. */
    if (!g_annsLoaded || g_refreshAnns) { refreshAnnounces(); g_annsLoaded = true; }

    std::vector<RowSpec> tC, tM;

    if (g_id < 0) {
        /* g_id < 0 spans two very different situations. A configured slot exists
         * in persistent storage the instant we open, but its mailbox isn't up
         * until rnsd starts and the delivery dest connects — seconds after a
         * reset. Only say "create one" when there is genuinely nothing to bring
         * up; otherwise reassure that it's coming. */
        std::vector<int> en, dis;
        configuredIds(en, dis);
        const char* msg =
            !en.empty() || storageExists("s.lxmf.identity_pending")
                         ? "Waiting for initialization…"                :
            !dis.empty() ? "Identity disabled.\nEnable it in Settings." :
                           "No active identity.\nCreate one in Settings.";
        tC.push_back(emptySpec(msg));
        applyRows(s_listC, g_rowsC, std::move(tC), keepScroll, g_chunkC);
        applyRows(s_listM, g_rowsM, std::move(tM), keepScroll, g_chunkM);   /* clears the mesh list */
        return;
    }

    long now = nowMonoS();   /* announce stamps are monotonic since-boot, not wall time */

    /* ---- Contacts tab: conversations, newest-comms first, each with a
     * last-heard-announce badge. ---- */
    std::string nC = lower(trim(g_qContacts));
    /* Read the conversation list from the maintained directory — never the
       message store. Peers with at least one message (count>0) are
       conversations, and so are those whose messages the user deleted while
       keeping the contact (kept); the rest are announce-only contacts. */
    g_convScan.clear();
    char cprefix[64];
    snprintf(cprefix, sizeof cprefix, "s.lxmf.id.%d.contacts", g_id);
    storageForEach(cprefix, convCb);
    std::vector<Conv> convs;
    for (auto& c : g_convScan) if (c.count > 0 || c.kept) convs.push_back(c);
    std::sort(convs.begin(), convs.end(), [](const Conv& a, const Conv& b) { return a.ts > b.ts; });

    int cRows = 0;

    /* "New": a bare 32- or 64-hex query for a peer we don't already have a thread with. */
    std::string nCh = hexAddr(nC);
    if (isHex32(nCh)) {
        bool known = false;
        for (auto& c : convs) if (c.peer == nCh) { known = true; break; }
        if (!known) {
            tC.push_back(groupSpec("New"));
            RowSpec s; s.kind = RK_PEER; s.key = "\x01.new"; s.peer = nCh;
            s.title = "Message this address"; s.sub = nCh; s.titleColor = lv_color_white();
            s.sig = "N|" + nCh;
            tC.push_back(std::move(s));
            cRows++;
        }
    }

    for (auto& c : convs) {
        std::string nm = peerName(c.peer);
        if (!qmatch(nC, nm, c.peer)) continue;
        long la = lastAnnounce(c.peer);
        RowSpec s; s.kind = RK_CONTACT; s.key = c.peer; s.peer = c.peer;
        s.title = nm;
        s.sub = (c.preview_mine ? "You: " : "") + printable(c.preview, true);
        s.age = la > 0 ? relAge(now - la) : std::string();
        s.titleColor = lv_color_white(); s.unread = c.unread;
        s.group = c.group;
        s.sig = "C|" + nm + "|" + s.sub + "|" + std::to_string(c.unread);   /* age excluded on purpose */
        /* The icon raster lands off-task; a row drawn before it did is rebuilt
         * once it has (groupIconSettle dirties the list). */
        if (c.group) s.sig += lcdIconReady("group", groupIconPx()) ? "|G" : "|g";
        tC.push_back(std::move(s));
        cRows++;
    }
    if (cRows == 0)
        tC.push_back(emptySpec(nC.empty() ? "No conversations yet.\nSearch the mesh tab." : "No matches."));

    /* ---- On the Mesh: every dest heard within the expiry window, newest first,
     * badged by recency. No dedup with Contacts — a peer can appear in both. ---- */
    std::string nM = lower(trim(g_qMesh));
    int expire = storageGetInt("s.lxmf.on_mesh_expire", 3600);   /* 0 = show all */
    int shown = 0, total = 0;
    std::string nMh = hexAddr(nM);
    bool exactShown = false;
    for (auto& an : g_anns) {
        if (expire > 0 && an.last > 0 && (now - an.last) > expire) continue;   /* too old */
        std::string nm = an.name.empty() ? peerName(an.hash) : an.name;
        if (!qmatch(nM, nm, an.hash)) continue;
        total++;
        if (shown >= MESH_ROW_CAP) continue;
        if (an.hash == nMh) exactShown = true;
        RowSpec s; s.kind = RK_PEER; s.key = an.hash; s.peer = an.hash;
        s.title = nm; s.sub = an.hash;
        s.age = an.last > 0 ? relAge(now - an.last) : std::string();
        s.titleColor = lv_color_white();
        s.sig = "P|" + nm;                          /* age/last excluded: a re-announce reorders, no churn */
        tM.push_back(std::move(s));
        shown++;
    }
    if (total > shown) {
        char foot[48];
        snprintf(foot, sizeof foot, "+%d more — search to narrow", total - shown);
        tM.push_back(groupSpec(foot));
    }
    if (isHex32(nMh) && !exactShown) {
        RowSpec s; s.kind = RK_PEER; s.key = "\x01.new"; s.peer = nMh;
        s.title = "Message this address"; s.sub = nMh; s.titleColor = lv_color_white();
        s.sig = "N|" + nMh;
        tM.insert(tM.begin(), std::move(s));
        tM.insert(tM.begin(), groupSpec("New"));
        shown++;
    }
    if (shown == 0)
        tM.push_back(emptySpec(nM.empty() ? "Nothing heard recently." : "No matches."));

    applyRows(s_listC, g_rowsC, std::move(tC), keepScroll, g_chunkC);
    applyRows(s_listM, g_rowsM, std::move(tM), keepScroll, g_chunkM);
}

/* ---- tabs ---- */

void styleTab(lv_obj_t* b, bool active) {
    if (!b) return;
    lv_obj_set_style_bg_color(b, active ? lv_color_hex(0x2563a0) : lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
}

void setActiveTab(int n, bool keepScroll) {
    g_activeTab = n;
    bool c = (n == 0);
    if (s_tabContacts) { if (c) lv_obj_remove_flag(s_tabContacts, LV_OBJ_FLAG_HIDDEN);
                         else    lv_obj_add_flag  (s_tabContacts, LV_OBJ_FLAG_HIDDEN); }
    if (s_tabMesh)     { if (c) lv_obj_add_flag   (s_tabMesh,     LV_OBJ_FLAG_HIDDEN);
                         else    lv_obj_remove_flag(s_tabMesh,     LV_OBJ_FLAG_HIDDEN); }
    styleTab(s_tabBtnC, c);
    styleTab(s_tabBtnM, !c);
    lv_obj_t* shown  = c ? s_listC   : s_listM;
    lv_obj_t* search = c ? s_searchC : s_searchM;
    /* Switching tabs / fresh open starts at the top, so focusing the search box
     * there is harmless. Returning from a conversation (keepScroll) must stay put:
     * pin the scroll across the focus so the search box doesn't drag it up. */
    if (!keepScroll) {
        if (shown) lv_obj_scroll_to_y(shown, 0, LV_ANIM_OFF);
        deferFocus(search);                          /* type-to-search on the shown tab */
    } else {
        deferFocusPinScroll(search, shown);          /* keyboard ready, list stays put */
    }
    /* Announce churn is ignored while the mesh column is hidden (see
       onStorageChange). If any arrived meanwhile and it's now the visible tab,
       fold them in with one coalesced rebuild. */
    if (!c && g_refreshAnns) { g_listDirty = true; scheduleRefresh(); }
}

void onTabClick(lv_event_t* e) {
    setActiveTab((int)(intptr_t)lv_event_get_user_data(e));
}

/* ---- search boxes (one per tab) ---- */

void searchTimerCb(lv_timer_t*) {
    g_searchTimer = nullptr;   /* one-shot: LVGL deletes it after this returns */
    rebuildList();
}

void onSearchChanged(lv_event_t* e) {
    lv_obj_t* ta = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const char* t = lv_textarea_get_text(ta);
    (ta == s_searchM ? g_qMesh : g_qContacts) = t ? t : "";
    /* Postpone the rebuild to SEARCH_DEBOUNCE_MS after the last keystroke so a
     * fast typist isn't fighting a per-key rebuild (see SEARCH_DEBOUNCE_MS). */
    if (g_searchTimer) {
        lv_timer_reset(g_searchTimer);
    } else {
        g_searchTimer = lv_timer_create(searchTimerCb, SEARCH_DEBOUNCE_MS, nullptr);
        lv_timer_set_repeat_count(g_searchTimer, 1);
    }
}

void onSearchEnter(lv_event_t* e) {
    /* Enter flushes any pending debounce, then opens the thread if the query is
     * a bare 32- or 64-hex address (start a conversation with an exact dest). */
    if (g_searchTimer) {
        lv_timer_delete(g_searchTimer);
        g_searchTimer = nullptr;
        rebuildList();
    }
    lv_obj_t* ta = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    std::string needle = hexAddr(lower(ta == s_searchM ? g_qMesh : g_qContacts));
    if (isHex32(needle)) addAndOpen(needle);
}

/* One tab page: a single vertical scroll list whose first child is the search
 * box, so the search scrolls away with the rows instead of staying pinned. The
 * page and the list are the same object; rebuildList clears only the rows
 * (children >= 1) and leaves the search — and its text/focus — in place. */
lv_obj_t* buildTabPage(lv_obj_t*& page, lv_obj_t*& search, const char* placeholder) {
    page = lv_obj_create(s_contacts);           /* scrollable (default) — this IS the list */
    lv_obj_remove_style_all(page);
    lv_obj_set_width(page, lv_pct(100));
    lv_obj_set_flex_grow(page, 1);
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(page, 2, 0);

    search = lv_textarea_create(page);          /* child 0 — scrolls with the rows */
    lv_textarea_set_one_line(search, true);
    lv_textarea_set_placeholder_text(search, placeholder);
    lv_obj_set_style_text_font(search, kFont, 0);
    lv_obj_set_style_pad_ver(search, 2, 0);
    lv_obj_set_style_pad_hor(search, 6, 0);
    lv_obj_set_width(search, lv_pct(100));
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), search);
    lcdKeyboardAttach(search);                  /* no keys on the device → tap types */
    lv_obj_add_event_cb(search, onSearchChanged, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(search, onSearchEnter,   LV_EVENT_READY,         nullptr);

    return page;   /* rows are appended after `search` */
}

lv_obj_t* mkTabButton(lv_obj_t* bar, const char* text, int idx) {
    lv_obj_t* b = lv_button_create(bar);
    lv_obj_remove_style_all(b);
    lv_obj_set_flex_grow(b, 1);
    lv_obj_set_height(b, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(b, 4, 0);
    lv_obj_set_style_pad_ver(b, 3, 0);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* l = mkLabel(b, text, lv_color_white());
    lv_obj_center(l);
    lv_obj_add_event_cb(b, onTabClick, LV_EVENT_CLICKED, (void*)(intptr_t)idx);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), b);
    return b;
}

/* ---- "check the propagation nodes now" (envelope, right of the tabs) ----
 *
 * The only by-hand check there is: the settings pane owns the node list and
 * the poll interval, this owns "go and look". Present only while a node is
 * configured, since with none there is nothing to ask. The check itself runs
 * in the firmware's sync machine, so the acknowledgement is a buttonless
 * notice that clears itself after PN_TOAST_MS or on a tap. */

const uint32_t PN_TOAST_MS = 3000;

void closePnToast() {
    if (s_pnToastTimer) { lv_timer_delete(s_pnToastTimer); s_pnToastTimer = nullptr; }
    if (s_pnToast)      { lv_obj_delete(s_pnToast);        s_pnToast = nullptr; }
}

void showPnToast(int nodes) {
    if (!s_contacts) return;
    closePnToast();

    /* Transparent full-page catcher: a tap anywhere dismisses, and nothing
     * underneath acts on the same tap. */
    s_pnToast = lv_obj_create(s_contacts);
    lv_obj_remove_style_all(s_pnToast);
    lv_obj_set_size(s_pnToast, lv_pct(100), lv_pct(100));
    lv_obj_add_flag(s_pnToast, LV_OBJ_FLAG_FLOATING);
    lv_obj_add_flag(s_pnToast, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_pnToast, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_pnToast, [](lv_event_t*) { closePnToast(); },
                        LV_EVENT_CLICKED, nullptr);

    lv_obj_t* box = lv_obj_create(s_pnToast);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, lv_pct(85));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 6, 0);
    lv_obj_set_style_pad_all(box, 10, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* l = mkLabel(box, std::string("Checking your configured propagation ") +
                               (nodes == 1 ? "node" : "nodes") +
                               " will happen in the background", lv_color_white());
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));

    s_pnToastTimer = lv_timer_create([](lv_timer_t*) {
        s_pnToastTimer = nullptr;   /* one-shot: LVGL frees it after this returns */
        closePnToast();
    }, PN_TOAST_MS, nullptr);
    lv_timer_set_repeat_count(s_pnToastTimer, 1);
}

void onPnCheckClick(lv_event_t*) {
    int nodes = (int)pnList().size();
    if (nodes == 0) return;
    storageSet("lxmf.cmd.pn_sync", "all");
    showPnToast(nodes);
}

/* Hide the button while the node list is empty — it is built once, so this
 * runs on every s.lxmf.pn change too. */
void reflectPnButton() {
    if (!s_pnBtn) return;
    if (pnList().empty()) lv_obj_add_flag   (s_pnBtn, LV_OBJ_FLAG_HIDDEN);
    else                  lv_obj_remove_flag(s_pnBtn, LV_OBJ_FLAG_HIDDEN);
}

/* ---- new group (group glyph, left of the envelope) ---- */

/* Present while an account is open: a group is made from its contacts and
 * owned by it. */
void reflectGroupButton() {
    if (!s_grpBtn) return;
    if (g_id < 0) lv_obj_add_flag   (s_grpBtn, LV_OBJ_FLAG_HIDDEN);
    else          lv_obj_remove_flag(s_grpBtn, LV_OBJ_FLAG_HIDDEN);
}

/* The group glyph rasterizes off-task. Re-apply it until it lands, then let the
 * contact rows that were drawn without it rebuild. */
int g_grpIconTicks = 0;
bool applyGroupIcon() {
    if (s_grpBtnImg) applyIcon(s_grpBtnImg, "group", groupIconPx(), lv_color_hex(0xc0c8d0));
    else             lcdIconRequest("group", groupIconPx());
    return lcdIconReady("group", groupIconPx());
}
void groupIconSettle() {
    if (g_grpIconTimer || applyGroupIcon()) return;
    g_grpIconTicks = 0;
    g_grpIconTimer = lv_timer_create([](lv_timer_t* t) {
        bool ready = applyGroupIcon();
        if (!ready && ++g_grpIconTicks < 40) return;   /* ~4 s cap */
        lv_timer_delete(t);
        g_grpIconTimer = nullptr;
        if (ready) { g_listDirty = true; scheduleRefresh(); }
    }, 100, nullptr);
}

/* The create-group page, and the same page adding members to an existing group:
 * the open account's conversations as a checklist (never a group, never one of
 * this device's own addresses, never somebody already in it), plus a name when
 * creating. */
lv_obj_t* s_grpName = nullptr;          /* the name field (creating only) */
lv_obj_t* s_grpHide = nullptr;          /* "Hide group name" — kept out of the group's
                                           announce (creating only) */
lv_obj_t* s_grpGo   = nullptr;          /* Create / Add */
std::vector<std::pair<lv_obj_t*, std::string>> g_grpPicks;   /* checkbox → peer */
int         g_grpSlot = -1;             /* -1 = creating; else the group slot being added to */
std::string g_grpPeer;                  /* that group's address — the way back to its page */
bool        g_grpInfoFromThread = false;

void closeGroupPage() {
    if (s_grpPage) lv_obj_delete(s_grpPage);
    s_grpPage = nullptr; s_grpName = nullptr; s_grpGo = nullptr; s_grpHide = nullptr;
    g_grpPicks.clear();
}

void groupPageBack() {
    int slot = g_grpSlot;
    std::string peer = g_grpPeer;
    bool fromThread = g_grpInfoFromThread;
    closeGroupPage();
    lcdKeyboardClose();
    if (slot >= 0 && !peer.empty()) {
        showInfo(peer);
        g_infoFromThread = fromThread;   /* its back chevron returns where it did before */
    } else {
        showContacts();
    }
}

/* Create / Add is live once somebody is ticked and, when creating, named. */
void groupPageReflect() {
    if (!s_grpGo) return;
    bool any = false;
    for (auto& p : g_grpPicks) if (lv_obj_has_state(p.first, LV_STATE_CHECKED)) { any = true; break; }
    bool named = g_grpSlot >= 0 ||
                 (s_grpName && !trim(lv_textarea_get_text(s_grpName)).empty());
    if (any && named) lv_obj_remove_state(s_grpGo, LV_STATE_DISABLED);
    else              lv_obj_add_state(s_grpGo, LV_STATE_DISABLED);
}

void onGroupGo(lv_event_t*) {
    if (g_id < 0 || !s_grpGo || lv_obj_has_state(s_grpGo, LV_STATE_DISABLED)) return;
    std::string list;
    for (auto& p : g_grpPicks) {
        if (!lv_obj_has_state(p.first, LV_STATE_CHECKED)) continue;
        if (!list.empty()) list += ',';
        list += p.second;
    }
    if (list.empty()) return;
    if (g_grpSlot < 0) {
        std::string name = trim(lv_textarea_get_text(s_grpName));
        if (name.empty()) return;
        for (auto& c : name) if (c == '|') c = '/';   /* '|' separates the command's fields */
        bool hide = s_grpHide && lv_obj_has_state(s_grpHide, LV_STATE_CHECKED);
        storageSet("lxmf.cmd.group_new",
                   (std::to_string(g_id) + "|" + name + "|" + list + "|" +
                    (hide ? "1" : "0")).c_str());
    } else {
        char k[48];
        snprintf(k, sizeof k, "lxmf.id.%d.cmd.member_add", g_grpSlot);
        storageSet(k, list.c_str());
    }
    groupPageBack();
}

void showGroupPage(int slot, const std::string& groupPeer) {
    if (g_id < 0 || !s_layer) return;
    refreshFont();
    g_grpInfoFromThread = slot >= 0 && g_infoFromThread;
    closeInfo();
    closeGroupPage();
    if (s_thread)   lv_obj_add_flag(s_thread,   LV_OBJ_FLAG_HIDDEN);
    if (s_contacts) lv_obj_add_flag(s_contacts, LV_OBJ_FLAG_HIDDEN);
    g_grpSlot = slot;
    g_grpPeer = groupPeer;

    s_grpPage = lv_obj_create(s_layer);
    lv_obj_remove_style_all(s_grpPage);
    lv_obj_set_size(s_grpPage, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_grpPage, lv_color_hex(0x10141a), 0);
    lv_obj_set_style_bg_opa(s_grpPage, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(s_grpPage, LV_FLEX_FLOW_COLUMN);

    lv_obj_t* hdr = lv_obj_create(s_grpPage);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, lv_pct(100), HDR_H);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x222b38), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_t* back = mkLabel(hdr, LV_SYMBOL_LEFT, lv_color_white());
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(back, 12);
    lv_obj_add_event_cb(back, [](lv_event_t*) { groupPageBack(); }, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), back);
    lv_obj_t* title = mkLabel(hdr, slot < 0 ? std::string("New group")
                                            : "Add to " + peerName(groupPeer),
                              lv_color_white());
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 28, 0);

    lv_obj_t* body = lv_obj_create(s_grpPage);
    lv_obj_remove_style_all(body);
    lv_obj_set_width(body, lv_pct(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(body, 8, 0);
    lv_obj_set_style_pad_ver(body, 6, 0);
    lv_obj_set_style_pad_row(body, 4, 0);

    if (slot < 0) {
        mkLabel(body, "Name", lv_color_hex(0x8a93a0));
        s_grpName = lv_textarea_create(body);
        lv_textarea_set_one_line(s_grpName, true);
        lv_textarea_set_placeholder_text(s_grpName, "Group name");
        lv_obj_set_style_text_font(s_grpName, kFont, 0);
        lv_obj_set_style_pad_ver(s_grpName, 2, 0);
        lv_obj_set_style_pad_hor(s_grpName, 6, 0);
        lv_obj_set_width(s_grpName, lv_pct(100));
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_grpName);
        lcdKeyboardAttach(s_grpName);
        lv_obj_add_event_cb(s_grpName, [](lv_event_t*) { groupPageReflect(); },
                            LV_EVENT_VALUE_CHANGED, nullptr);
        /* Hidden by default: the name stays out of the group's announce, and
         * members learn it from the group itself. */
        s_grpHide = lv_checkbox_create(body);
        lv_checkbox_set_text(s_grpHide, "Hide group name");
        lv_obj_set_style_text_font(s_grpHide, kFont, 0);
        lv_obj_set_style_text_color(s_grpHide, lv_color_white(), 0);
        lv_obj_add_state(s_grpHide, LV_STATE_CHECKED);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_grpHide);
    }

    mkLabel(body, slot < 0 ? "Members" : "Add", lv_color_hex(0x8a93a0));
    std::set<std::string> already;
    if (slot >= 0)
        for (auto& c : scanContacts(slot)) if (c.member) already.insert(c.peer);
    std::vector<CRec> cands;
    for (auto& c : scanContacts(g_id)) {
        if (c.group || (c.count <= 0 && !c.kept)) continue;
        if (already.count(c.peer) || isOwnDest(c.peer)) continue;
        cands.push_back(c);
    }
    std::sort(cands.begin(), cands.end(),
              [](const CRec& a, const CRec& b) { return lower(recName(a)) < lower(recName(b)); });
    for (auto& c : cands) {
        lv_obj_t* cb = lv_checkbox_create(body);
        lv_checkbox_set_text(cb, recName(c).c_str());
        lv_obj_set_style_text_font(cb, kFont, 0);
        lv_obj_set_style_text_color(cb, lv_color_white(), 0);
        lv_obj_add_event_cb(cb, [](lv_event_t*) { groupPageReflect(); },
                            LV_EVENT_VALUE_CHANGED, nullptr);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), cb);
        g_grpPicks.emplace_back(cb, c.peer);
    }
    if (g_grpPicks.empty())
        mkLabel(body, slot < 0 ? "No conversations to make a group from."
                               : "Everyone you talk to is in it already.",
                lv_color_hex(0x8a93a0));

    s_grpGo = lv_button_create(body);
    lv_obj_remove_style_all(s_grpGo);
    lv_obj_set_size(s_grpGo, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_grpGo, lv_color_hex(0x2563a0), 0);
    lv_obj_set_style_bg_color(s_grpGo, lv_color_hex(0x3a414a), LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(s_grpGo, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_grpGo, 4, 0);
    lv_obj_set_style_pad_ver(s_grpGo, 4, 0);
    lv_obj_set_style_pad_hor(s_grpGo, 14, 0);
    lv_obj_set_style_margin_top(s_grpGo, 4, 0);
    mkLabel(s_grpGo, slot < 0 ? "Create" : "Add", lv_color_white());
    lv_obj_add_event_cb(s_grpGo, onGroupGo, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_grpGo);
    groupPageReflect();

    deferFocus(s_grpName ? s_grpName : back);
}

/* Record USER scrolls on the mesh list so the live announce-refresh backs off
 * while you're browsing (see refreshTimerCb's MESH_SCROLL_QUIET_MS gate). A user
 * drag is dispatched while an input device is being processed; the rebuild's own
 * scroll-restore runs from a timer with no active indev, so it's ignored here —
 * otherwise every rebuild would re-arm the quiet window and starve itself. */
void onMeshScroll(lv_event_t*) {
    if (lv_indev_active()) g_lastMeshScroll = millis();
}

void buildContactsScreen() {
    s_contacts = lv_obj_create(s_layer);
    lv_obj_remove_style_all(s_contacts);
    lv_obj_set_size(s_contacts, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_contacts, lv_color_hex(0x10141a), 0);
    lv_obj_set_style_bg_opa(s_contacts, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(s_contacts, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(s_contacts, 4, 0);
    lv_obj_set_style_pad_ver(s_contacts, 1, 0);
    lv_obj_set_style_pad_row(s_contacts, 2, 0);

    /* Tab bar: two equal buttons, plus the narrow envelope check button. */
    lv_obj_t* bar = lv_obj_create(s_contacts);
    lv_obj_remove_style_all(bar);
    lv_obj_set_width(bar, lv_pct(100));
    lv_obj_set_height(bar, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(bar, 3, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    s_tabBtnC = mkTabButton(bar, "Contacts",    0);
    s_tabBtnM = mkTabButton(bar, "On the Mesh", 1);

    /* New group: not a tab either, the group glyph at its own width. */
    s_grpBtn = lv_button_create(bar);
    lv_obj_remove_style_all(s_grpBtn);
    lv_obj_set_size(s_grpBtn, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_grpBtn, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(s_grpBtn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_grpBtn, 4, 0);
    lv_obj_set_style_pad_ver(s_grpBtn, 3, 0);
    lv_obj_set_style_pad_hor(s_grpBtn, 6, 0);
    lv_obj_set_style_min_height(s_grpBtn, lv_font_get_line_height(kFont) + 6, 0);
    lv_obj_remove_flag(s_grpBtn, LV_OBJ_FLAG_SCROLLABLE);
    /* "+" and the group glyph: this makes a new group, it does not open one. */
    lv_obj_set_flex_flow(s_grpBtn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_grpBtn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_grpBtn, 2, 0);
    mkLabel(s_grpBtn, "+", lv_color_hex(0xc0c8d0));
    s_grpBtnImg = lv_image_create(s_grpBtn);
    lv_obj_remove_flag(s_grpBtnImg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_grpBtn, [](lv_event_t*) { showGroupPage(-1, ""); },
                        LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_grpBtn);
    reflectGroupButton();
    groupIconSettle();

    /* Not a tab: no flex-grow (it takes only the envelope's width), no active
     * styling, and it never changes which page is shown. */
    s_pnBtn = lv_button_create(bar);
    lv_obj_remove_style_all(s_pnBtn);
    lv_obj_set_size(s_pnBtn, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_pnBtn, lv_color_hex(0x20262e), 0);
    lv_obj_set_style_bg_opa(s_pnBtn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_pnBtn, 4, 0);
    lv_obj_set_style_pad_ver(s_pnBtn, 3, 0);
    lv_obj_set_style_pad_hor(s_pnBtn, 8, 0);
    lv_obj_remove_flag(s_pnBtn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(mkLabel(s_pnBtn, LV_SYMBOL_ENVELOPE, lv_color_hex(0xc0c8d0)));
    lv_obj_add_event_cb(s_pnBtn, onPnCheckClick, LV_EVENT_CLICKED, nullptr);
    if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), s_pnBtn);
    reflectPnButton();

    s_listC = buildTabPage(s_tabContacts, s_searchC, "Search contacts or 32-hex");
    s_listM = buildTabPage(s_tabMesh,     s_searchM, "Search the mesh");
    lv_obj_add_event_cb(s_listM, onMeshScroll, LV_EVENT_SCROLL, nullptr);   /* throttle gate */

    setActiveTab(g_activeTab);   /* Contacts by default; also styles the tab bar */
}

/* ---- identity picker ---- */

void onIdPick(lv_event_t* e) {
    int n = (int)(intptr_t)lv_event_get_user_data(e);
    /* Re-picking the identity already in view is a "never mind": go back to the
     * conversation the picker covered rather than dropping the user at the top
     * of its contact list. Only reachable from the tile-tap picker — the
     * first-open one has nothing behind it. */
    if (n == g_id && !g_curPeer.empty()) {
        openThread(g_curPeer);
        return;
    }
    selectId(n);
    showContacts();
    maybeOpenPending();       /* resume a nomad-tapped open under the chosen identity */
}

void showIdPicker(const std::vector<int>& ids) {
    if (!s_idpick) {
        s_idpick = lv_obj_create(s_layer);
        lv_obj_remove_style_all(s_idpick);
        lv_obj_set_size(s_idpick, lv_pct(100), lv_pct(100));
        lv_obj_set_style_bg_color(s_idpick, lv_color_hex(0x10141a), 0);
        lv_obj_set_style_bg_opa(s_idpick, LV_OPA_COVER, 0);
        lv_obj_set_flex_flow(s_idpick, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_hor(s_idpick, 6, 0);
        lv_obj_set_style_pad_ver(s_idpick, 4, 0);
        lv_obj_set_style_pad_row(s_idpick, 4, 0);
    }
    lv_obj_clean(s_idpick);
    if (s_contacts) lv_obj_add_flag(s_contacts, LV_OBJ_FLAG_HIDDEN);
    if (s_thread)   lv_obj_add_flag(s_thread,   LV_OBJ_FLAG_HIDDEN);
    lcdProgramFullscreen(false);

    mkLabel(s_idpick, "Select identity", lv_color_hex(0x8a93a0));

    lv_obj_t* first = nullptr;
    for (int n : ids) {
        lv_obj_t* b = lv_button_create(s_idpick);
        lv_obj_remove_style_all(b);
        lv_obj_set_width(b, lv_pct(100));
        lv_obj_set_height(b, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x20262e), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 4, 0);
        lv_obj_set_style_pad_ver(b, 4, 0);
        lv_obj_set_style_pad_hor(b, 8, 0);
        lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(b, 1, 0);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(b, onIdPick, LV_EVENT_CLICKED, (void*)(intptr_t)n);
        if (lcdInputGroup()) lv_group_add_obj(lcdInputGroup(), b);
        if (!first) first = b;

        mkLabel(b, idLabel(n), lv_color_white());
        /* Both addresses this account has: the delivery destination peers
         * write to, and the identity underneath it — what a node sees when
         * this account identifies on a link, and what an operator matches
         * against an allow list. */
        char dk[40];
        snprintf(dk, sizeof dk, "lxmf.id.%d.dest_hash", n);
        std::string dh = storageGetStr(dk, "");
        mkLabel(b, dh.empty() ? std::string("(announcing…)")
                              : "addr " + dh.substr(0, 16) + "…",
                lv_color_hex(0x8a93a0));
        snprintf(dk, sizeof dk, "lxmf.id.%d.identity_hash", n);
        std::string ih = storageGetStr(dk, "");
        if (!ih.empty())
            mkLabel(b, "id   " + ih.substr(0, 16) + "…", lv_color_hex(0x6b7480));
    }
    lv_obj_remove_flag(s_idpick, LV_OBJ_FLAG_HIDDEN);
    deferFocus(first);
}

/* Every tap on the launcher tile asks which account again, so the second and
 * further identities stay reachable without stopping the app. The other two
 * ways in already carry their answer: a recents switch resumes work in
 * progress, and lcdShowProgram() (a tapped `lxmf@` link) means a specific
 * conversation under the identity already chosen. */
void offerIdPickerOnLaunch(ShowFrom from) {
    if (!s_layer || from != ShowFrom::LAUNCHER) return;
    if (s_idpick && !lv_obj_has_flag(s_idpick, LV_OBJ_FLAG_HIDDEN)) return;  /* already asking */
    std::vector<int> ids;
    loadedIds(ids);
    if (ids.size() > 1) showIdPicker(ids);
}

/* Back out of the tile-tap picker. It is an overlay on work already in
 * progress, so dismissing it returns to that work; with nothing chosen yet
 * there is nothing behind it and Back falls through to Home as before. Without
 * this, backing out of the picker leaves every screen hidden and a later
 * recents switch lands on a blank app. */
bool dismissIdPicker() {
    if (!s_idpick || lv_obj_has_flag(s_idpick, LV_OBJ_FLAG_HIDDEN)) return false;
    if (g_id < 0) return false;
    if (!g_curPeer.empty()) openThread(g_curPeer);
    else                    showContacts();
    return true;
}

/* Route to the right first screen for the current identity set: picker (>1),
 * straight into the list (exactly 1), or the list's guidance (none). Routes on
 * *loaded* identities (dest hash known), not connected ones, so stored history
 * shows the moment the identity loads — seconds before its mailbox comes up.
 * Called on open and whenever the identity set changes while still unpicked. */
void routeByIdentity() {
    std::vector<int> ids;
    loadedIds(ids);
    if (ids.size() > 1) {
        showIdPicker(ids);
    } else if (ids.size() == 1) {
        selectId(ids[0]);
        showContacts();
    } else {
        g_id = -1;
        g_msgsPrefix.clear();
        g_msgs.clear();
        showContacts();
    }
}

/* ---- live updates: storage change -> refresh whatever's shown ---- */

/* Coalesce list rebuilds: the on-the-mesh announce stream can fire many times a
 * second, and each rebuild walks the announce catalogue + clears the list (which
 * resets the scroll). Schedule at most one rebuild per window; rebuildList keeps
 * the scroll position across it so a live update never snaps you to the top. */
/* Coalesced view refresh. A single message's queued→sending→sent→delivered
 * walk, a markRead sweep, or the announce firehose each fires many change
 * notifications in a burst; running a full refreshMsgs (O(msgs²)) + rebuild
 * INLINE on every one — as the thread view used to, uncoalesced — melts the
 * LCD task. Fold the burst into one debounced pass that runs only the walks
 * the pending changes actually dirtied. (The optimistic send bubble is drawn
 * directly in the send handler, so this delay never affects your own send.) */
void refreshTimerCb(lv_timer_t*) {
    g_refreshPending = false;
    if (g_id < 0) { g_refreshMsgs = g_refreshAnns = g_listDirty = false; return; }
    /* Flags are cleared by the branch that CONSUMES them, not up front: a change
     * that arrives while a conversation is open updates the thread (clearing
     * g_refreshMsgs) but must keep g_refreshAnns / g_listDirty so the list still
     * rebuilds when you return to it. */
    if (s_thread && !lv_obj_has_flag(s_thread, LV_OBJ_FLAG_HIDDEN)) {
        if (g_refreshMsgs) { refreshMsgs(); rebuildThread(); g_refreshMsgs = false; }
        composeReflectUp();        /* enable/label compose the instant `up` flips */
        applyThreadIcons();        /* follow link open/close/teardown; re-source icons after a zoom reset */
    } else if (s_contacts && !lv_obj_has_flag(s_contacts, LV_OBJ_FLAG_HIDDEN)) {
        /* Only rebuild when something actually changed — a plain return from a
         * conversation must not churn (or move the scroll). The list reads the
         * contacts directory + g_anns; it never needs the g_msgs walk. */
        if (g_listDirty) {
            /* While the On-the-Mesh column is the visible tab, its data is the
               announce firehose. Throttle its live rebuild: at most once per
               MESH_MIN_REBUILD_MS, and not at all while the list has been scrolled
               within the last MESH_SCROLL_QUIET_MS. If gated, re-arm for the
               remaining quiet time and keep the dirty flags so the update still
               lands once things settle. The Contacts tab isn't announce-driven
               (see onStorageChange), so its changes stay on the fast 200 ms path. */
            bool meshVisible = s_tabMesh && !lv_obj_has_flag(s_tabMesh, LV_OBJ_FLAG_HIDDEN);
            if (meshVisible) {
                uint32_t now = millis();
                uint32_t wait = 0;
                if (now - g_lastMeshBuild  < MESH_MIN_REBUILD_MS)
                    wait = MESH_MIN_REBUILD_MS  - (now - g_lastMeshBuild);
                if (now - g_lastMeshScroll < MESH_SCROLL_QUIET_MS)
                    wait = std::max(wait, MESH_SCROLL_QUIET_MS - (now - g_lastMeshScroll));
                if (wait > 0) { scheduleRefreshIn(wait); return; }
                g_lastMeshBuild = now;
            }
            rebuildList(true);   /* refreshes g_anns (mesh column) itself */
            g_refreshMsgs = g_refreshAnns = g_listDirty = false;
            g_listBuiltId = g_id;
        }
    }
}
void scheduleRefreshIn(uint32_t ms) {
    if (g_refreshPending) return;
    g_refreshPending = true;
    lv_timer_t* t = lv_timer_create(refreshTimerCb, ms, nullptr);
    lv_timer_set_repeat_count(t, 1);
}
void scheduleRefresh() { scheduleRefreshIn(200); }

/* Keys that can change WHICH identities exist, as against traffic inside one.
 * Re-routing rebuilds the picker and re-grabs focus, so an arriving message
 * (also under `s.lxmf.id.<n>.`) must not read as an identity appearing. */
bool identitySetKey(const char* key) {
    const char* dot = strrchr(key, '.');
    if (!dot) return false;
    const char* f = dot + 1;
    return !strcmp(f, "dest_hash") || !strcmp(f, "ready") ||
           !strcmp(f, "label")     || !strcmp(f, "enabled") ||
           !strcmp(f, "kind");     /* a slot turning out to be a group is no account */
}

void onStorageChange(const char* key, const char*) {
    if (!s_layer) return;
    /* Not yet committed to a slot: re-route only when the identity set itself
     * may have changed. */
    if (g_id < 0) {
        if (key && identitySetKey(key)) routeByIdentity();
        return;
    }
    /* The owner's member list on an open group page follows the group's own
     * contacts directory. */
    if (key && s_members) {
        char gp[112];
        if (g_infoGroup >= 0)
            snprintf(gp, sizeof gp, "s.lxmf.id.%d.contacts", g_infoGroup);
        else
            snprintf(gp, sizeof gp, "s.lxmf.id.%d.contacts.%s.members", g_id, g_infoPeer.c_str());
        if (!strncmp(key, gp, strlen(gp))) fillMembers();
    }
    /* A group's answer to "who got this" lands on the record the detail page shows. */
    if (key && s_rcptBox && strstr(key, ".group_receipts")) fillReceipts();
    /* Flag which walk the change dirtied and coalesce; refreshTimerCb does the
       expensive work once per window. Announce churn touches only the mesh
       column, never the msg walk or the open thread. */
    if (key && strncmp(key, "lxmf.announces", 14) == 0) {
        g_refreshAnns = true;
        /* Announce-only change: it feeds the On-the-Mesh column and nothing else.
           A rebuild walks + sorts the whole (up to thousands) announce catalogue
           and re-creates every row; on a busy mesh announces fire several times a
           second, so dirtying the list on each one pegs the lcd task while you're
           just sitting on the Contacts tab — whose rows come from the contacts
           directory, not announces. Dirty the list only while the mesh column is
           the visible tab; setActiveTab folds accumulated announces back in when
           you switch to it. */
        if (s_contacts && !lv_obj_has_flag(s_contacts, LV_OBJ_FLAG_HIDDEN)
            && s_tabMesh && !lv_obj_has_flag(s_tabMesh, LV_OBJ_FLAG_HIDDEN))
            g_listDirty = true;
    } else {
        g_refreshMsgs = true;
        g_listDirty = true;   /* a contact row (preview/unread) may have changed */
    }
    scheduleRefresh();
}

/* The node list changed in settings: the envelope button appears with the
 * first node and goes away with the last. */
void onPnListChange(const char*, const char*) {
    if (!s_layer) return;
    reflectPnButton();
}

/* Screen woke: if the open thread is scrolled to the newest, the messages that
 * arrived while asleep are now in view — clear their unread. */
void onStandbyChange(const char* /*key*/, const char* val) {
    if (!s_layer) return;
    if (val && atoi(val) == 0 && threadReading()) markRead(g_curPeer);
}

/* Layer eviction frees every widget; null our handles so a storage change
 * arriving after close (the subscription outlives the layer) early-returns
 * instead of touching freed objects. The next open rebuilds from scratch. */
void onLayerDelete(lv_event_t*) {
    s_layer = nullptr; s_idpick = nullptr; s_contacts = nullptr;
    s_tabBtnC = nullptr; s_tabBtnM = nullptr; s_tabContacts = nullptr; s_tabMesh = nullptr;
    s_pnBtn = nullptr; s_pnToast = nullptr;   /* widgets went with the layer */
    if (s_pnToastTimer) { lv_timer_delete(s_pnToastTimer); s_pnToastTimer = nullptr; }
    s_grpBtn = nullptr; s_grpBtnImg = nullptr; s_grpPage = nullptr;
    s_grpName = nullptr; s_grpGo = nullptr; s_grpHide = nullptr; g_grpPicks.clear();
    s_members = nullptr; g_infoGroup = -1; s_rcptBox = nullptr;
    if (g_grpIconTimer) { lv_timer_delete(g_grpIconTimer); g_grpIconTimer = nullptr; }
    s_searchC = nullptr; s_searchM = nullptr; s_listC = nullptr; s_listM = nullptr;
    s_thread = nullptr; s_msgList = nullptr; s_bubbles = nullptr;
    s_earlierBtn = nullptr; s_newerBtn = nullptr; s_newerLbl = nullptr; s_loading = nullptr;
    s_stickyDate = nullptr; s_stickyLbl = nullptr;
    s_sdWarn = nullptr; s_sdWarnLbl = nullptr;
    if (g_sdTimer) { lv_timer_delete(g_sdTimer); g_sdTimer = nullptr; }
    s_histWrap = nullptr; s_histList = nullptr; s_histBubbles = nullptr;
    s_histEarlier = nullptr; s_histNewer = nullptr; s_histNewerLbl = nullptr;
    g_histDateSeps.clear();
    s_send = nullptr; s_sendIcon = nullptr; s_rc = nullptr; s_comp = nullptr; s_composePill = nullptr; s_collapsePill = nullptr;
    g_bubbles.clear();   /* bubble widgets went with the layer — drop dangling refs */
    g_dateSeps.clear();  /* separator widgets went with the layer too */
    /* Pending timers would touch freed widgets — drop them. */
    if (g_threadLoadTimer) { lv_timer_delete(g_threadLoadTimer); g_threadLoadTimer = nullptr; }
    if (g_stickyFadeTimer) { lv_timer_delete(g_stickyFadeTimer); g_stickyFadeTimer = nullptr; }
    if (g_iconSettle)      { lv_timer_delete(g_iconSettle);      g_iconSettle      = nullptr; }
    if (g_flashTimer)      { lv_timer_delete(g_flashTimer);      g_flashTimer      = nullptr; }
    g_flashObj = nullptr; g_selLabel = nullptr; g_selText.clear();
    g_needMsgLoad = false;
    /* A pending chunked populate would build rows into freed widgets — drop it,
     * then forget the list-row models (their widgets went with the layer). */
    cancelChunk(g_chunkC); cancelChunk(g_chunkM);
    g_rowsC.clear(); g_rowsM.clear();
    s_compose = nullptr; s_threadName = nullptr; s_threadDown = nullptr; s_threadLink = nullptr; s_threadSig = nullptr;
    s_replyBar = nullptr; s_replyWho = nullptr; s_replyLbl = nullptr;
    s_msgActs = nullptr; s_msgConfirm = nullptr; g_actsKey.clear(); g_delKey.clear();
    g_replyKey.clear(); g_replyMid.clear(); g_replyQuote.clear();
    s_info = nullptr; s_msgDetail = nullptr; s_confirm = nullptr; s_pingLbl = nullptr; s_resendDlg = nullptr; s_resendDd = nullptr; g_infoPeer.clear();
    g_focusTarget = nullptr;
    g_refreshPending = false; g_refreshMsgs = false; g_refreshAnns = false;
    /* A queued search rebuild would touch freed widgets — drop it. */
    if (g_searchTimer) { lv_timer_delete(g_searchTimer); g_searchTimer = nullptr; }
}

/* ---- entry point (lcd task, on first open of a fresh layer) ---- */

void lxmfApp(void* arg) {
    refreshFont();   /* vector UI font live before any label / printable() */
    s_layer = static_cast<lv_obj_t*>(arg);
    s_idpick = nullptr; s_contacts = nullptr;
    s_tabBtnC = nullptr; s_tabBtnM = nullptr; s_tabContacts = nullptr; s_tabMesh = nullptr;
    s_pnBtn = nullptr; s_pnToast = nullptr; s_pnToastTimer = nullptr;   /* prior onLayerDelete freed the timer */
    s_grpBtn = nullptr; s_grpBtnImg = nullptr; s_grpPage = nullptr; g_grpIconTimer = nullptr;
    s_grpName = nullptr; s_grpGo = nullptr; s_grpHide = nullptr; g_grpPicks.clear();
    s_members = nullptr; g_infoGroup = -1; s_rcptBox = nullptr;
    s_searchC = nullptr; s_searchM = nullptr; s_listC = nullptr; s_listM = nullptr;
    s_thread = nullptr; s_msgList = nullptr; s_bubbles = nullptr; s_compose = nullptr;
    s_earlierBtn = nullptr; s_newerBtn = nullptr; s_newerLbl = nullptr; s_loading = nullptr;
    s_stickyDate = nullptr; s_stickyLbl = nullptr;
    s_sdWarn = nullptr; s_sdWarnLbl = nullptr;
    g_sdTimer = lv_timer_create(sdTickCb, 1000, nullptr);   /* prior onLayerDelete freed the last */
    s_histWrap = nullptr; s_histList = nullptr; s_histBubbles = nullptr;
    s_histEarlier = nullptr; s_histNewer = nullptr; s_histNewerLbl = nullptr;
    s_send = nullptr; s_sendIcon = nullptr; s_rc = nullptr; s_comp = nullptr; s_composePill = nullptr; s_collapsePill = nullptr;
    s_replyBar = nullptr; s_replyWho = nullptr; s_replyLbl = nullptr;
    s_msgActs = nullptr; s_msgConfirm = nullptr; g_actsKey.clear(); g_delKey.clear();
    g_replyKey.clear(); g_replyMid.clear(); g_replyQuote.clear();
    g_selLabel = nullptr; g_selText.clear(); g_flashObj = nullptr; g_flashTimer = nullptr;
    g_bubbles.clear(); g_dateSeps.clear(); g_histDateSeps.clear();
    g_histRefs.clear(); g_histAnchor.clear();
    g_leftAt.clear();                          /* fresh layer: every conversation opens at its newest */
    g_threadLoadTimer = nullptr; g_stickyFadeTimer = nullptr; g_iconSettle = nullptr;   /* prior onLayerDelete freed them */
    g_needMsgLoad = false;
    g_winLo = g_winHi = 0; g_atNewest = true; g_anchorMid.clear();
    s_threadName = nullptr; s_threadDown = nullptr; s_threadLink = nullptr; s_threadSig = nullptr;
    s_info = nullptr; s_msgDetail = nullptr; s_confirm = nullptr; s_pingLbl = nullptr; s_resendDlg = nullptr; s_resendDd = nullptr; g_infoPeer.clear(); g_infoFromThread = false;
    g_curPeer.clear(); g_qContacts.clear(); g_qMesh.clear();
    g_activeTab = 0;   /* Contacts tab selected by default on each fresh open */
    g_id = -1; g_msgsPrefix.clear(); g_msgs.clear();
    g_refreshPending = false; g_refreshMsgs = false; g_refreshAnns = false;
    g_rowsC.clear(); g_rowsM.clear();          /* fresh empty layer → empty row models */
    g_chunkC = nullptr; g_chunkM = nullptr;    /* prior layer's onLayerDelete already freed them */
    g_annsLoaded = false;                      /* reload the announce catalogue on first build */
    g_searchTimer = nullptr;   /* prior layer's onLayerDelete already freed it */
    /* The list is drawn into a brand-new (empty) layer on every open, so the
     * "already built for this identity" short-circuit must start unset — else a
     * reopen after the app is stopped/evicted sees g_listBuiltId still matching
     * the identity, skips the initial populate, and shows an empty list. */
    g_listBuiltId = -2; g_listDirty = false;

    lv_obj_add_event_cb(s_layer, onLayerDelete, LV_EVENT_DELETE, nullptr);

    buildContactsScreen();      /* built once; hidden/shown by the router */

    /* Subscribe BEFORE the first route, not after. routeByIdentity reads the
     * identity set out of storage, and lxmf publishes it from its own task: a
     * dest_hash landing between that read and this subscription is a
     * notification nobody asked for yet, and the app then sits on "waiting for
     * initialization" until it is closed and reopened. Callbacks are delivered
     * on the lcd task's pump, so none can run inside this function. */
    if (!g_subscribed) {
        storageSubscribeChanges("s.lxmf.id",      onStorageChange);   /* msgs + contacts */
        storageSubscribeChanges("lxmf.id",        onStorageChange);   /* identity ready/dest edge */
        storageSubscribeChanges("lxmf.announces", onStorageChange);   /* on-the-mesh column */
        storageSubscribeChanges("s.lxmf.pn",      onPnListChange);    /* show/hide the envelope button */
        storageSubscribeChanges("lxmf.ping",      onPingChange);      /* contact info page's Ping result */
        /* The radio's own measurements, which the same label prints. They are
         * published on iface-lora's beat, not the probe's, so without this the
         * line a first probe was too early to see never appears. Watched via
         * each radio slot's meas_gen counter, which moves once per
         * publication: the lora.<n>.meas prefix fires once per changed field
         * and floods the lcd inbox. */
        storageSubscribeChanges("lora.0.meas_gen", onPingChange);
        storageSubscribeChanges("lora.1.meas_gen", onPingChange);
        storageSubscribeChanges("lora.2.meas_gen", onPingChange);
        storageSubscribeChanges("lora.3.meas_gen", onPingChange);
        storageSubscribeChanges("sys.standby",    onStandbyChange);   /* wake → clear unread if reading */
        g_subscribed = true;
    }

    routeByIdentity();          /* picker (>1) else straight into the list */
}

}  // namespace

/* LxmfApp — the LXMessenger launcher program as an LcdApp (and thus a Service).
 * onCreate builds the three screens; cleanup on eviction is handled by the
 * layer's own onLayerDelete (it nulls every handle so a late storage change
 * early-returns), so no onClose is needed. Declared in lxmf_app.h (global, so
 * the generated services: trampoline can `new` it); defined here where the
 * file-static UI state lives. */
LxmfApp::LxmfApp() : LcdApp({ .name = "LXMF", .iconBasename = "lxmf" }) {}

void LxmfApp::onCreate(lv_obj_t* root) { lxmfApp(root); }

void LxmfApp::onShow() { offerIdPickerOnLaunch(shownFrom()); }

bool LxmfApp::onBack() { return dismissIdPicker(); }

/* LxmfApp::appInit — the boot-task half of bring-up, run once by LcdApp::onInit()
 * right after it hops the launcher-tile install onto the lcd task. This whole
 * file lives under conditional/spangap-lcd/, compiled only when the lcd straddle
 * is staged, so no #if is needed — no lcd, no LxmfApp, no services: registration. */
void LxmfApp::appInit() {
    /* The on-device nomad browser writes a tapped contact's dest hash to
     * lxmf.url_lcd. Subscribe ON the lcd task (via lcdRun) so the callback is
     * delivered there and may touch LVGL directly — and register here at init,
     * not in lxmfApp, so the trigger works even if LXMF was never opened. */
    lcdRun([](void*) { storageSubscribeChanges("lxmf.url_lcd", onLcdOpenUrl); });

    /* Gateway/infrastructure signal bars in the system status bar (left of the
     * battery), plus the subscriptions that keep the status bar, the open thread's
     * header and the contact-list rows in step with the gw and per-contact signal
     * records. Registered ON the lcd task so the callbacks may touch LVGL, and here
     * at init (not in lxmfApp) so the status-bar bars work even if LXMF is never
     * opened. The bars widget lives in the shell status bar and outlives every app
     * layer, so it is never nulled by onLayerDelete. */
    lcdRun([](void*) {
        lv_obj_t* slot = lcdStatusbarAddIndicator();
        s_gwBars = slot ? makeSignalBars(slot) : nullptr;
        setSignalBars(s_gwBars, 0);                       /* hidden until a sample lands */
        storageSubscribeChanges("rnsd.gw",     onSignalChange);
        /* The radios' per-peer measurements, through each radio slot's
         * meas_gen counter: one notify per publication, where the
         * lora.<n>.meas prefix would send one per changed field. */
        storageSubscribeChanges("lora.0.meas_gen", onSignalChange);
        storageSubscribeChanges("lora.1.meas_gen", onSignalChange);
        storageSubscribeChanges("lora.2.meas_gen", onSignalChange);
        storageSubscribeChanges("lora.3.meas_gen", onSignalChange);
        gwSignalUpdate();
        /* Proxy arrow: the Channel to the server holding this identity's
         * account, hidden while this device answers on its own address. Rides
         * the lxmf.id live tree (proxy_link edges), same lcd-task discipline. */
        lv_obj_t* rslot = lcdStatusbarAddIndicator();
        s_proxyInd = rslot ? makeProxyArrow(rslot, lv_color_hex(0x888888)) : nullptr;
        if (s_proxyInd) lv_obj_add_flag(s_proxyInd, LV_OBJ_FLAG_HIDDEN);
        storageSubscribeChanges("lxmf.id", proxyStatusUpdate);
        proxyStatusUpdate();
        /* Drive the age-fade between packets: re-evaluate the gw bars' opacity
         * every 20 s (≈90 steps across the 30-min fade), which also drops them
         * once fully faded. Cheap; the storage callbacks handle value changes. */
        lv_timer_create([](lv_timer_t*) { gwSignalUpdate(); updateThreadSignal(); },
                        20000, nullptr);
    });
}
