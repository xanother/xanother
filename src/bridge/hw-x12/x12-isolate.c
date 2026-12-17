// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

// the x11 window isolation: a client sees only itself and the windows
// of its own process tree. x11 window ids are global and guessable by
// design, so the bridge cloaks every lookup of a foreign window as
// BadWindow - the same answer a nonexistent id gets. the model follows
// the x12 canon: a client sees nothing it was not granted.
//
// the grants:
//   the manager - the holder of SubstructureRedirect on the root -
//   sees the whole tree, fvwm and taskbars need it
//   process names listed in X12_BRIDGE_GRANTS get the same full view
//   everyone else sees own windows plus windows of child processes,
//   tracked through the peer credential of the unix socket and the
//   /proc parent chain
//
// request policy beyond the cloak:
//   QueryTree lists only visible children. In desktop mode, an app
//   can follow its window's frame to keep its root geometry current.
//   QueryPointer reports motion only inside your own windows and
//   refuses the root query, xeyes stops following the cursor the
//   moment it leaves the eye window
//   TranslateCoords maps through the same "alone on the screen" lie
//   GetImage on root is the screencopy privilege, manager or capture cookie
//   QueryKeymap lies an empty map
//   SendEvent client messages may follow the manager channel (the
//   ewmh request path), synthetic input is manager only
//   root grabs and GrabServer are manager only
//
// known limits of this wave: swapped (big endian) clients bypass the
// request wraps - the lookup cloak still holds for them - and window
// event payloads are not scrubbed yet (above-sibling ids can leak)

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <limits.h>
#include <sys/types.h>
#include <X11/X.h>
#include <X11/Xproto.h>

#include "os.h"
#include "dix.h"
#include "dixstruct.h"
#include "scrnintstr.h"
#include "windowstr.h"
#include "propertyst.h"
#include "selection.h"
#include "extnsionst.h"
#include <X11/extensions/shmproto.h>
#include <X11/extensions/damageproto.h>
#include <X11/Xatom.h>
#include "inputstr.h"
#include "input.h"
#include "inpututils.h"
#include "resource.h"
#include "dixaccess.h"
#include "swaprep.h"
#include "xace.h"
#include "xacestr.h"
#include "os/osdep.h"

#define SAME_SCREENS(a, b) \
    ((a).pScreen == (b).pScreen)

// the dix request procs have no public header, they live in the
// dispatch tables
extern int ProcQueryKeymap(ClientPtr client);
extern int ProcSendEvent(ClientPtr client);

#include "x12-isolate.h"

// DIX zeroes this storage for each connection, even on slot reuse.
struct iso_client {
    pid_t pid;              // peer pid of the unix socket, 0 = unknown
    int resolved;
    int group_checked, grouped;
    int grant_env;          // the process name is in X12_BRIDGE_GRANTS
    int grant_mgr;          // holds SubstructureRedirect on the root
};

static DevPrivateKeyRec iso_key;

// pid to ppid pairs so the process tree walk stays cheap
struct iso_pp {
    pid_t pid;
    pid_t ppid;
};
static struct iso_pp iso_pp[64];

// the wrapped request procs
static int (*orig_query_tree)(ClientPtr);
static int (*orig_send_event)(ClientPtr);
static int (*orig_change_window_attributes)(ClientPtr);
static int desktop_coords;
// Application cookies group sibling X11 connections. Capture-enabled
// launches get their own group, distinct from an ordinary app launch.
#define X12_COOKIE_BYTES 16
#define X12_APP_GROUPS 1024
static unsigned char app_keys[X12_APP_GROUPS][X12_COOKIE_BYTES];
static unsigned char share_keys[X12_APP_GROUPS][X12_COOKIE_BYTES];
static unsigned char obs_key[1][X12_COOKIE_BYTES];
static size_t app_count, share_count, obs_count;

static const void *
client_cookie(ClientPtr client)
{
    const char *name;
    char *data;
    unsigned short name_len, len;

    if (!AuthorizationFromID(AuthorizationIDOfClient(client), &name_len, &name,
                             &len, &data) ||
        name_len != 18 || memcmp(name, "MIT-MAGIC-COOKIE-1", 18) ||
        len != X12_COOKIE_BYTES)
        return NULL;
    return data;
}

static int
has_cookie(const void *cookie, const unsigned char keys[][X12_COOKIE_BYTES],
           size_t count)
{
    if (!cookie) return 0;
    for (size_t i = 0; i < count; i++)
        if (!memcmp(cookie, keys[i], X12_COOKIE_BYTES))
            return 1;
    return 0;
}

static struct iso_client *iso_client(ClientPtr client);

static int
same_app(ClientPtr a, ClientPtr b)
{
    if ((!app_count && !share_count) || !b || b->clientGone ||
        AuthorizationIDOfClient(a) != AuthorizationIDOfClient(b))
        return 0;

    struct iso_client *ic = iso_client(a);
    if (!ic->group_checked) {
        const void *cookie = client_cookie(a);
        ic->grouped = has_cookie(cookie, app_keys, app_count) ||
                      has_cookie(cookie, share_keys, share_count);
        ic->group_checked = 1;
    }
    return ic->grouped;
}

static int
capture_client(ClientPtr client)
{
    if (!obs_count && !share_count) return 0;
    const void *cookie = client_cookie(client);
    return has_cookie(cookie, obs_key, obs_count) ||
           has_cookie(cookie, share_keys, share_count);
}

static int
capture_root_access(ClientPtr client)
{
    if (!obs_count && !share_count) return 0;
    if (client->majorOp != X_GetImage) {
        ExtensionEntry *shm = CheckExtension("MIT-SHM");
        ExtensionEntry *damage = CheckExtension("DAMAGE");
        if (damage && client->majorOp == damage->base &&
            client->minorOp == X_DamageCreate)
            return capture_client(client);
        if (!shm || client->majorOp != shm->base ||
            client->minorOp != X_ShmGetImage)
            return 0;
    }
    int allowed = capture_client(client);
    static int logged[2];
    if (!logged[allowed]) {
        logged[allowed] = 1;
        ErrorF("X12 capture: root read %s\n", allowed ? "authorized" : "denied");
    }
    return allowed;
}
static int (*orig_grab_server)(ClientPtr);

static pid_t iso_peer_pid(ClientPtr client);

// one denial line per process: a toolkit that lost a root event mask
// or a root grab sees the refusal as an x error and may silently
// misrender - the session log must name the offender
static void
iso_log_denial(ClientPtr client, const char *what)
{
    static pid_t last_pid;
    static char last_what[32];
    pid_t pid = iso_peer_pid(client);

    if (pid > 0 && pid == last_pid && !strcmp(last_what, what)) {
        return;
    }
    char path[64], comm[64];
    comm[0] = 0;
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fgets(comm, sizeof(comm), f))
            comm[strcspn(comm, "\n")] = 0;
        fclose(f);
    }
    ErrorF("X12: %s denied for %s (pid %d)\n", what,
           comm[0] ? comm : "unknown", (int)pid);
    if (pid > 0) {
        last_pid = pid;
        snprintf(last_what, sizeof(last_what), "%s", what);
    }
}

static pid_t
iso_peer_pid(ClientPtr client)
{
    OsCommPtr oc = (OsCommPtr)client->osPrivate;
    struct ucred cred;
    socklen_t len = sizeof(cred);

    if (!oc || oc->fd < 0) {
        return 0;
    }
    if (getsockopt(oc->fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return 0;
    }
    return cred.pid;
}

// the process name lives in /proc/pid/comm, short and newline capped
static int
iso_granted(pid_t pid)
{
    const char *env = getenv("X12_BRIDGE_GRANTS");
    char path[64], comm[64];
    FILE *f;

    if (!env || !*env || pid <= 0) {
        return 0;
    }
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    if (!fgets(comm, sizeof(comm), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    comm[strcspn(comm, "\n")] = 0;
    for (const char *p = env; *p; ) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == strlen(comm) && !strncmp(p, comm, n)) {
            return 1;
        }
        if (!e) {
            break;
        }
        p = e + 1;
    }
    return 0;
}

static pid_t
iso_ppid(pid_t pid)
{
    char path[64], buf[1024];
    char *rp;
    int ppid = 0;
    FILE *f;
    size_t got;

    if (pid <= 1) {
        return 0;
    }
    for (int i = 0; i < 64; i++) {
        if (iso_pp[i].pid == pid && iso_pp[i].ppid > 0) {
            return iso_pp[i].ppid;
        }
    }
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    got = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[got] = 0;
    // the comm field is parenthesized and may hold spaces, the state
    // and parent pid sit right after the closing paren
    rp = strrchr(buf, ')');
    if (!rp || sscanf(rp + 1, " %*c %d", &ppid) != 1) {
        return 0;
    }
    struct iso_pp *slot = &iso_pp[((unsigned)pid ^ ((unsigned)pid >> 6)) & 63];
    slot->pid = pid;
    slot->ppid = (pid_t)ppid;
    return (pid_t)ppid;
}

// is "pid" the ancestor itself or lives below it in the process tree
static int
iso_is_descendant(pid_t pid, pid_t ancestor)
{
    if (pid <= 0 || ancestor <= 0) {
        return 0;
    }
    for (int depth = 0; depth < 64; depth++) {
        if (pid == ancestor) {
            return 1;
        }
        pid = iso_ppid(pid);
        if (pid <= 1) {
            return 0;
        }
    }
    return 0;
}

static struct iso_client *
iso_client(ClientPtr client)
{
    struct iso_client *ic = dixLookupPrivate(&client->devPrivates, &iso_key);
    if (!ic->resolved) {
        ic->pid = iso_peer_pid(client);
        ic->grant_env = iso_granted(ic->pid);
        ic->resolved = 1;
    }
    return ic;
}

static int
iso_view_all(ClientPtr client)
{
    struct iso_client *ic = iso_client(client);
    return ic && (ic->grant_env || ic->grant_mgr);
}

Bool
x12_isolate_display_control(void)
{
    ClientPtr client = GetCurrentClient();
    return !client || client == serverClient || iso_view_all(client);
}

// the pid behind a client index, 0 when the client is gone or came in
// over a transport without peer credentials
static pid_t
iso_pid_of_index(int idx)
{
    if (idx <= 0 || idx >= MAXCLIENTS || !clients[idx]) {
        return 0;
    }
    struct iso_client *ic = iso_client(clients[idx]);
    return ic ? ic->pid : 0;
}

// the core rule: own windows, server minted windows, windows of your
// own process tree. everything else is a wall
static int
iso_window_visible(ClientPtr client, WindowPtr w)
{
    if (w->parent == NULL) {
        return 1;               // the root, special cased per request
    }
    int owner = CLIENT_ID(w->drawable.id);
    if (owner == 0) {
        return 1;               // server minted windows
    }
    if (owner == client->index) {
        return 1;
    }
    if (iso_view_all(client)) return 1;
    if (owner>0 && owner<MAXCLIENTS && same_app(client,clients[owner])) return 1;
    pid_t owner_pid = iso_pid_of_index(owner);
    if (owner_pid == 0 || client->index < 0) {
        return 0;               // unknown owner, fail closed
    }
    struct iso_client *ic = iso_client(client);
    if (!ic || ic->pid <= 0) {
        return 0;
    }
    if (owner_pid == ic->pid) {
        return 1;
    }
    // windows of child processes belong to the family view
    return iso_is_descendant(owner_pid, ic->pid);
}

// the highest window of your own world - the toplevel you live in,
// stopped at the first ancestor the cloak hides (the wm frame). the
// "alone on the screen" lie places this window at the screen origin
static WindowPtr
iso_own_toplevel(ClientPtr client, WindowPtr w)
{
    while (w->parent && w->parent->parent &&
           iso_window_visible(client, w->parent)) {
        w = w->parent;
    }
    return w;
}

// a client message may follow the manager channel: to the root (the
// ewmh request path) or to a window the manager owns. synthetic
// input never gets this shortcut
static int
iso_send_channel(ClientPtr client, WindowPtr w)
{
    xSendEventReq *req = (xSendEventReq *)client->requestBuffer;
    CARD8 etype = *(CARD8 *)&req->event;
    int owner;

    if (etype != ClientMessage) {
        return 0;
    }
    if (w->parent == NULL) {
        return 1;
    }
    if (iso_window_visible(client, w)) {
        return 1;
    }
    owner = CLIENT_ID(w->drawable.id);
    if (owner <= 0 || owner >= MAXCLIENTS || !clients[owner]) {
        return 0;
    }
    return iso_view_all(clients[owner]);
}

// GTK watches the WM's EWMH support window before enabling client-side
// dragging. Only accept the window named by the root and owned by the WM.
static int
wm_support(WindowPtr w)
{
    int idx = CLIENT_ID(w->drawable.id);
    if (idx <= 0 || idx >= MAXCLIENTS || !clients[idx] ||
        !iso_view_all(clients[idx])) return 0;
    Atom check = MakeAtom("_NET_SUPPORTING_WM_CHECK", sizeof("_NET_SUPPORTING_WM_CHECK")-1, FALSE);
    for (PropertyPtr p = wUserProps(w->drawable.pScreen->root); p; p = p->next)
        if (p->propertyName == check && p->type == XA_WINDOW && p->format == 32 &&
            p->size == 1 && p->data && *(CARD32 *)p->data == w->drawable.id)
            return 1;
    return 0;
}

// Chromium follows ReparentNotify with geometry queries and a structure
// subscription on the frame. The root redirect owner creates the frame,
// and only a client with a window directly inside it can track its bounds.
static Bool
desktop_frame(ClientPtr client, WindowPtr frame)
{
    if (!desktop_coords || !frame->parent || frame->parent->parent)
        return FALSE;
    int owner = CLIENT_ID(frame->drawable.id);
    if (owner <= 0 || owner >= MAXCLIENTS || !clients[owner])
        return FALSE;
    struct iso_client *wm = iso_client(clients[owner]);
    if (!wm || !wm->grant_mgr)
        return FALSE;
    for (WindowPtr child = frame->firstChild; child; child = child->nextSib)
        if (CLIENT_ID(child->drawable.id) == client->index)
            return TRUE;
    return FALSE;
}

// Only the rescue binary alongside the installed X server may inspect
// WM_CLASS to locate a hidden Telegram window. No image or title access.
static int
rescue_peer(ClientPtr client)
{
    char file[PATH_MAX], peer[64];
    struct stat expected, actual;
    ssize_t n = readlink("/proc/self/exe", file, sizeof(file)-1);
    if (n <= 0 || n >= (ssize_t)sizeof(file)-1) return 0;
    file[n] = 0;
    char *base = strrchr(file, '/');
    if (!base || (base-file)+sizeof("/x12-rescue") > sizeof(file)) return 0;
    strcpy(base,"/x12-rescue");
    snprintf(peer,sizeof(peer),"/proc/%ld/exe",(long)iso_peer_pid(client));
    return stat(file,&expected)==0 && stat(peer,&actual)==0 &&
           expected.st_dev==actual.st_dev && expected.st_ino==actual.st_ino;
}

// A conversion authorizes the current selection owner to answer on
// just the requested window/property. The grant dies with the window.
// A requestor may ask for TARGETS and text without waiting between requests.
// Bound storage per window. Reusing the same property supersedes its grant.
#define CONVERSION_SLOTS 4
static DevPrivateKeyRec conversion_key;
static int (*orig_convert)(ClientPtr);
struct conversion {
    Atom selection, target, property;
    XID owner;
    CARD32 expires;
    TimeStamp change;
};

static Atom dnd_atom(const char *name);

static int
iso_convert(ClientPtr client)
{
    REQUEST(xConvertSelectionReq);
    REQUEST_SIZE_MATCH(xConvertSelectionReq);
    WindowPtr w;
    Selection *sel;
    int rc = orig_convert(client);
    if (rc != Success || CLIENT_ID(stuff->requestor) != client->index ||
        (stuff->selection != XA_PRIMARY &&
         stuff->selection != MakeAtom("CLIPBOARD",9,FALSE) &&
         stuff->selection != dnd_atom("XdndSelection")) ||
        dixLookupWindow(&w,stuff->requestor,client,DixSetAttrAccess) != Success ||
        dixLookupSelection(&sel,stuff->selection,client,DixReadAccess) != Success ||
        !sel->window) return rc;
    struct conversion *c = dixLookupPrivate(&w->devPrivates,&conversion_key);
    Atom prop = stuff->property ? stuff->property : stuff->target;
    CARD32 now = GetTimeInMillis();
    int slot = 0;
    for (int i=0; i<CONVERSION_SLOTS; i++) {
        if (c[i].property==prop) {
            slot=i;
            break;
        }
        if (!c[i].owner || (INT32)(c[i].expires-now)<=0 ||
            (c[slot].owner && (INT32)(c[i].expires-c[slot].expires)<0))
            slot=i;
    }
    c[slot] = (struct conversion){stuff->selection,stuff->target,prop,
        sel->window,now+10000,sel->lastTimeChanged};
    return rc;
}

static struct conversion *
conversion_match(ClientPtr client, WindowPtr w, struct conversion *c)
{
    if (!c->owner || (INT32)(c->expires-GetTimeInMillis()) <= 0) return NULL;
    Selection *sel;
    if (dixLookupSelection(&sel,c->selection,client,DixReadAccess) != Success ||
        sel->client != client || sel->window != c->owner ||
        CompareTimeStamps(sel->lastTimeChanged,c->change)!=SAMETIME) return NULL;
    switch (client->majorOp) {
    case X_GetGeometry:
    case X_QueryTree:
    case X_GetWindowAttributes:
        return c;
    case X_ChangeProperty: {
        xChangePropertyReq *q=client->requestBuffer;
        if (client->req_len >= sizeof(*q)/4 && q->window==w->drawable.id &&
            q->property==c->property && q->mode==PropModeReplace) return c;
        break;
    }
    case X_SendEvent: {
        xSendEventReq *q=client->requestBuffer;
        if (client->req_len==sizeof(*q)/4 && q->event.u.u.type==SelectionNotify &&
            !q->propagate && !q->eventMask && q->destination==w->drawable.id &&
            q->event.u.selectionNotify.requestor==q->destination &&
            q->event.u.selectionNotify.selection==c->selection &&
            q->event.u.selectionNotify.target==c->target &&
            (!q->event.u.selectionNotify.property ||
             q->event.u.selectionNotify.property==c->property)) return c;
        break;
    }
    }
    return NULL;
}

static struct conversion *
conversion_reply(ClientPtr client, WindowPtr w)
{
    struct conversion *c = dixLookupPrivate(&w->devPrivates,&conversion_key);
    for (int i=0; i<CONVERSION_SLOTS; i++)
        if (c[i].owner && conversion_match(client,w,&c[i])) return &c[i];
    return NULL;
}

// Drag and drop (XDND). Peers are cloaked from each other, so a drag gets a
// short lived window into the tree. A drag source is the XdndSelection owner
// that holds the pointer grab while a button is physically down. The target it
// sends XdndEnter to becomes its peer until XdndFinished or the timeout.
#define DND_GRACE_MS 30000

static struct {
    int source, target;         // client indexes, 0 = no session
    pid_t source_pid, target_pid;
    Window source_window, target_window;
    CARD32 expires;
} dnd;

static Atom
dnd_atom(const char *name)
{
    return MakeAtom(name, strlen(name), TRUE);
}

static int
dnd_dragging(ClientPtr client)
{
    Selection *sel;
    DeviceIntPtr mouse = PickPointer(client);
    GrabPtr grab = mouse ? mouse->deviceGrab.grab : NULL;

    if (!desktop_coords || !grab || CLIENT_ID(grab->resource) != client->index ||
        !mouse->button || !mouse->button->buttonsDown) {
        return 0;
    }
    return dixLookupSelection(&sel, dnd_atom("XdndSelection"), serverClient,
                              DixReadAccess) == Success &&
        sel->client == client;
}

static int
dnd_session(void)
{
    return dnd.source && (INT32)(dnd.expires - GetTimeInMillis()) > 0 &&
        iso_pid_of_index(dnd.source) == dnd.source_pid &&
        iso_pid_of_index(dnd.target) == dnd.target_pid;
}

// requests that only read where a window is, never what it shows
static int
dnd_geometry_request(ClientPtr client, Mask access)
{
    ExtensionEntry *shape = CheckExtension("SHAPE");

    switch (client->majorOp) {
    case X_QueryTree:
    case X_GetGeometry:
    case X_GetWindowAttributes:
    case X_TranslateCoords:
    case X_QueryPointer:
        return 1;
    case X_ChangeWindowAttributes: {
        xChangeWindowAttributesReq *q = client->requestBuffer;
        return client->req_len == sizeof(*q) / 4 + 1 &&
            q->valueMask == CWEventMask &&
            !(*(CARD32 *)(q + 1) & ~(StructureNotifyMask | PropertyChangeMask));
    }
    default:
        // SHAPE rectangle queries of the toolkit window cache
        return shape && client->majorOp == shape->base && access == DixGetAttrAccess;
    }
}

static int
dnd_property_request(ClientPtr client, const char *const *names)
{
    xGetPropertyReq *q = client->requestBuffer;

    if (client->majorOp != X_GetProperty ||
        client->req_len != sizeof(*q) / 4 || q->delete) {
        return 0;
    }
    for (; *names; names++) {
        if (q->property == dnd_atom(*names)) {
            return 1;
        }
    }
    return 0;
}

static int
dnd_message(ClientPtr client, const char *const *names)
{
    xSendEventReq *q = client->requestBuffer;

    if (client->majorOp != X_SendEvent || client->req_len != sizeof(*q) / 4 ||
        q->event.u.u.type != ClientMessage || q->event.u.u.detail != 32 ||
        q->propagate || q->eventMask) {
        return 0;
    }
    for (; *names; names++) {
        if (q->event.u.clientMessage.u.l.type == dnd_atom(*names)) {
            return 1;
        }
    }
    return 0;
}

static int
dnd_allows(ClientPtr client, WindowPtr w, Mask access)
{
    static const char *const find[] = {"WM_STATE", "XdndAware", "XdndProxy", NULL};
    static const char *const read[] = {"XdndTypeList", "XdndActionList",
        "XdndActionDescription", "WM_STATE", NULL};
    static const char *const out[] = {"XdndEnter", "XdndPosition", "XdndLeave",
        "XdndDrop", NULL};
    static const char *const back[] = {"XdndStatus", "XdndFinished", NULL};
    static const char *const enter[] = {"XdndEnter", NULL};
    static const char *const finished[] = {"XdndFinished", NULL};
    int owner = CLIENT_ID(w->drawable.id);
    int dragging = dnd_dragging(client);

    if (dragging) {
        if (dnd_geometry_request(client, access) ||
            dnd_property_request(client, find)) {
            return 1;
        }
        if (dnd_message(client, enter) && owner > 0 && owner < MAXCLIENTS) {
            xSendEventReq *q = client->requestBuffer;
            dnd.source = client->index;
            dnd.source_pid = iso_pid_of_index(client->index);
            dnd.source_window = q->event.u.clientMessage.u.l.longs0;
            dnd.target = owner;
            dnd.target_pid = iso_pid_of_index(owner);
            dnd.target_window = w->drawable.id;
            dnd.expires = GetTimeInMillis() + DND_GRACE_MS;
        }
    }
    if (!dnd_session()) {
        return 0;
    }
    if (client->index == dnd.source && w->drawable.id == dnd.target_window) {
        return dnd_message(client, out);
    }
    if (client->index == dnd.target && w->drawable.id == dnd.source_window &&
        owner == dnd.source) {
        if (dnd_message(client, finished)) {
            dnd.source = 0;
            return 1;
        }
        return dnd_message(client, back) || dnd_property_request(client, read) ||
            dnd_geometry_request(client, access);
    }
    return 0;
}

// the lookup cloak: every window lookup of dix funnels through this
// hook with the access mode the request asked for
static void
iso_resource(CallbackListPtr *pcbl, void *priv, void *data)
{
    XaceResourceAccessRec *rec = (XaceResourceAccessRec *)data;
    ClientPtr client = rec->client;
    WindowPtr w;

    (void)pcbl;
    (void)priv;
    if (!client || client->index == 0 || !rec->res) {
        return;
    }
    if (rec->rtype != X11_RESTYPE_WINDOW) {
        return;
    }
    w = (WindowPtr)rec->res;

    if (client->majorOp == X_SendEvent && iso_send_channel(client, w)) {
        if (desktop_coords && w->parent) dnd_allows(client, w, rec->access_mode);
        return;
    }

    if (w->parent == NULL) {
        // the root stays visible, but screen reads and root grabs are
        // privileges the manager holds
        if (!iso_view_all(client)) {
            if ((rec->access_mode & DixReadAccess) && !capture_root_access(client)) {
                rec->status = BadAccess;
            }
            if ((rec->access_mode & DixSetAttrAccess) &&
                (client->majorOp == X_GrabPointer ||
                 client->majorOp == X_GrabKeyboard ||
                 client->majorOp == X_GrabButton ||
                 client->majorOp == X_GrabKey)) {
                iso_log_denial(client, "root grab");
                rec->status = BadAccess;
            }
        }
        return;
    }

    // ProcDestroyWindow first authorizes the target, then looks up
    // its WM frame with DixRemoveAccess. Only the child is destroyed.
    if (desktop_coords && client->majorOp == X_DestroyWindow &&
        rec->access_mode == DixRemoveAccess) return;
    if (desktop_coords && client->majorOp == X_GetProperty &&
        client->req_len == sizeof(xGetPropertyReq)/4) {
        xGetPropertyReq *q = client->requestBuffer;
        if (!q->delete && q->property == XA_WM_CLASS && rescue_peer(client)) return;
        if (!q->delete && wm_support(w) &&
            (q->property == MakeAtom("_NET_SUPPORTING_WM_CHECK", sizeof("_NET_SUPPORTING_WM_CHECK")-1, FALSE) ||
             q->property == MakeAtom("_NET_WM_NAME", 12, FALSE))) return;
    }
    if ((client->majorOp == X_GetGeometry && rec->access_mode == DixGetAttrAccess) ||
        (client->majorOp == X_QueryTree && rec->access_mode == DixListAccess) ||
        (client->majorOp == X_TranslateCoords && rec->access_mode == DixGetAttrAccess)) {
        if (desktop_frame(client, w))
            return;
    }
    if (desktop_coords && client->majorOp == X_ChangeWindowAttributes &&
        client->req_len == sizeof(xChangeWindowAttributesReq)/4 + 1) {
        xChangeWindowAttributesReq *q = client->requestBuffer;
        if (q->valueMask == CWEventMask) {
            CARD32 events = *(CARD32 *)(q + 1);
            if (!(events & ~(StructureNotifyMask | PropertyChangeMask)) &&
                wm_support(w)) return;
            if (rec->access_mode == DixReceiveAccess &&
                !(events & ~StructureNotifyMask) && desktop_frame(client, w))
                return;
        }
    }
    // A renderer child (e.g. Electron) may query its own parent's window
    // attributes. Keep unrelated windows and image contents isolated.
    if (desktop_coords && client->majorOp == X_GetWindowAttributes) {
        pid_t owner = iso_pid_of_index(CLIENT_ID(w->drawable.id));
        struct iso_client *ic = iso_client(client);
        if (ic && owner > 1 && iso_is_descendant(ic->pid, owner)) return;
    }
    if (desktop_coords && orig_convert && conversion_reply(client,w)) return;
    if (!iso_window_visible(client, w) &&
        !(desktop_coords && dnd_allows(client, w, rec->access_mode))) {
        // BadValue maps to the type error value, BadWindow for windows
        rec->status = BadValue;
    }
}

// QueryTree lists visible children. Keep its parent consistent with
// ReparentNotify and GetGeometry for a tracked desktop frame.
static int
iso_query_tree(ClientPtr client)
{
    xQueryTreeReply rep;
    WindowPtr pWin, pChild, pHead, pParent;
    Window *ids = NULL;
    Window parent_id;
    int rc, n = 0;

    REQUEST(xResourceReq);
    REQUEST_SIZE_MATCH(xResourceReq);
    rc = dixLookupWindow(&pWin, stuff->id, client, DixListAccess);
    if (rc != Success) {
        return rc;
    }

    pHead = RealChildHead(pWin);
    for (pChild = pWin->lastChild; pChild != pHead; pChild = pChild->prevSib) {
        if (iso_window_visible(client, pChild) || dnd_dragging(client)) {
            n++;
        }
    }
    if (n) {
        int i = 0;
        ids = calloc((size_t)n, sizeof(Window));
        if (!ids) {
            return BadAlloc;
        }
        for (pChild = pWin->lastChild; pChild != pHead;
             pChild = pChild->prevSib) {
            if (iso_window_visible(client, pChild) || dnd_dragging(client)) {
                ids[i++] = pChild->drawable.id;
            }
        }
    }

    pParent = pWin->parent;
    if (!pParent) {
        parent_id = None;
    }
    else if (iso_window_visible(client, pParent) || desktop_frame(client, pParent)) {
        parent_id = pParent->drawable.id;
    }
    else {
        // the alone lie: behind your toplevel there is only the root
        parent_id = pParent->drawable.pScreen->root->drawable.id;
    }

    rep = (xQueryTreeReply) {
        .type = X_Reply,
        .sequenceNumber = client->sequence,
        .length = bytes_to_int32((long)n * sizeof(Window)),
        .root = pWin->drawable.pScreen->root->drawable.id,
        .parent = parent_id,
        .nChildren = n
    };
    WriteReplyToClient(client, sizeof(rep), &rep);
    if (n) {
        client->pSwapReplyFunc = (ReplySwapPtr)Swap32Write;
        WriteSwappedDataToClient(client, (long)n * sizeof(Window), ids);
        free(ids);
    }
    return Success;
}

// QueryPointer: the cursor exists only inside your own windows. the
// root query and the outside case answer "another screen" (the xeyes
// freeze), the inside case reports your own coordinates and hides the
// screen position behind the alone lie
static int
iso_query_pointer(ClientPtr client)
{
    xQueryPointerReply rep;
    WindowPtr pWin, t;
    DeviceIntPtr mouse = PickPointer(client);
    DeviceIntPtr keyboard;
    SpritePtr pSprite;
    struct iso_client *ic;
    int show = 0, rc;

    REQUEST(xResourceReq);
    REQUEST_SIZE_MATCH(xResourceReq);
    rc = dixLookupWindow(&pWin, stuff->id, client, DixGetAttrAccess);
    if (rc != Success) {
        return rc;
    }

    keyboard = GetMaster(mouse, MASTER_KEYBOARD);
    pSprite = mouse->spriteInfo->sprite;
    if (mouse->valuator->motionHintWindow) {
        MaybeStopHint(mouse, client);
    }
    ic = iso_client(client);

    rep = (xQueryPointerReply) {
        .type = X_Reply,
        .sequenceNumber = client->sequence,
        .length = 0,
        .mask = 0,
        .root = (GetCurrentRootWindow(mouse))->drawable.id,
        .rootX = pSprite->hot.x,
        .rootY = pSprite->hot.y,
        .child = None,
        .sameScreen = xFalse
    };

    if ((ic && (ic->grant_env || ic->grant_mgr)) ||
        (!pWin->parent && capture_client(client)) || dnd_dragging(client)) {
        show = 1;               // the manager answer is the true one
    }
    else if (desktop_coords && pSprite->hot.pScreen == pWin->drawable.pScreen &&
             pSprite->win && pSprite->win->parent &&
             CLIENT_ID(pSprite->win->drawable.id) != 0 &&
             iso_window_visible(client, pSprite->win)) {
        WindowPtr top = iso_own_toplevel(client, pSprite->win);
        if (!pWin->parent) {
            show = 1;
            rep.child = top->drawable.id;
        } else {
            for (t = pSprite->win; t; t = t->parent) {
                if (t == pWin) { show = 1; break; }
                if (t == top) break;
                if (t->parent == pWin) rep.child = t->drawable.id;
            }
        }
        if (show) {
            rep.winX = pSprite->hot.x - pWin->drawable.x;
            rep.winY = pSprite->hot.y - pWin->drawable.y;
        }
    }
    else if (!desktop_coords && pWin->parent != NULL &&
             pSprite->hot.pScreen == pWin->drawable.pScreen) {
        int wx = pSprite->hot.x - pWin->drawable.x;
        int wy = pSprite->hot.y - pWin->drawable.y;
        if (wx >= 0 && wx < (int)pWin->drawable.width &&
            wy >= 0 && wy < (int)pWin->drawable.height) {
            show = 1;
            rep.winX = wx;
            rep.winY = wy;
            // the alone lie: your window sits at the screen origin
            rep.rootX = wx;
            rep.rootY = wy;
            for (t = pSprite->win; t; t = t->parent) {
                if (t->parent == pWin) {
                    rep.child = t->drawable.id;
                    break;
                }
            }
        }
    }

    if (!show) { rep.rootX = rep.rootY = 0; rep.child = None; }
    if (show) {
        rep.sameScreen = xTrue;
        rep.mask = event_get_corestate(mouse, keyboard);
        if ((ic && (ic->grant_env || ic->grant_mgr)) || dnd_dragging(client)) {
            rep.winX = pSprite->hot.x - pWin->drawable.x;
            rep.winY = pSprite->hot.y - pWin->drawable.y;
            rep.rootX = pSprite->hot.x;
            rep.rootY = pSprite->hot.y;
            for (t = pSprite->win; t; t = t->parent) {
                if (t->parent == pWin) {
                    rep.child = t->drawable.id;
                    break;
                }
            }
        }
        else if (!pWin->parent) {
            // a root query by the capture viewer: the window relative
            // answer is the root answer on a single screen, zero here
            // put the obs cursor image in the top left corner
            rep.winX = rep.rootX;
            rep.winY = rep.rootY;
        }
    }

    WriteReplyToClient(client, sizeof(rep), &rep);
    return Success;
}

// TranslateCoords runs through the alone lie: to the root your world
// is placed at the origin, from the root the same shift applies in
// reverse. own to own translations are plain geometry
static int
iso_translate_coords(ClientPtr client)
{
    xTranslateCoordsReply rep;
    WindowPtr pWin, pDst;
    struct iso_client *ic;
    int rc;

    REQUEST(xTranslateCoordsReq);
    REQUEST_SIZE_MATCH(xTranslateCoordsReq);
    rc = dixLookupWindow(&pWin, stuff->srcWid, client, DixGetAttrAccess);
    if (rc != Success) {
        return rc;
    }
    rc = dixLookupWindow(&pDst, stuff->dstWid, client, DixGetAttrAccess);
    if (rc != Success) {
        return rc;
    }

    rep = (xTranslateCoordsReply) {
        .type = X_Reply,
        .sequenceNumber = client->sequence,
        .length = 0
    };
    if (!SAME_SCREENS(pWin->drawable, pDst->drawable)) {
        rep.sameScreen = xFalse;
        rep.child = None;
        rep.dstX = rep.dstY = 0;
    }
    else {
        INT16 x, y;

        rep.sameScreen = xTrue;
        rep.child = None;
        /* computing absolute coordinates -- adjust to destination later */
        x = pWin->drawable.x + stuff->srcX;
        y = pWin->drawable.y + stuff->srcY;

        ic = iso_client(client);
        if (!desktop_coords && ic && !(ic->grant_env || ic->grant_mgr)) {
            WindowPtr root = pDst->drawable.pScreen->root;
            if (pDst == root) {
                WindowPtr tl = iso_own_toplevel(client, pWin);
                x = (INT16)(x - tl->drawable.x);
                y = (INT16)(y - tl->drawable.y);
            }
            else if (pWin == root) {
                WindowPtr tl = iso_own_toplevel(client, pDst);
                x = (INT16)(x + tl->drawable.x);
                y = (INT16)(y + tl->drawable.y);
            }
        }

        pWin = pDst->firstChild;
        while (pWin) {
            BoxRec box;

            if ((pWin->mapped) &&
                (x >= pWin->drawable.x - wBorderWidth(pWin)) &&
                (x < pWin->drawable.x + (int)pWin->drawable.width +
                 wBorderWidth(pWin)) &&
                (y >= pWin->drawable.y - wBorderWidth(pWin)) &&
                (y < pWin->drawable.y + (int)pWin->drawable.height +
                 wBorderWidth(pWin))
                && (!wBoundingShape(pWin) ||
                    RegionContainsPoint(&pWin->borderSize, x, y, &box))
                && (!wInputShape(pWin) ||
                    RegionContainsPoint(wInputShape(pWin),
                                        x - pWin->drawable.x,
                                        y - pWin->drawable.y, &box))
                ) {
                if (iso_window_visible(client, pWin) || dnd_dragging(client)) {
                    rep.child = pWin->drawable.id;
                }
                pWin = (WindowPtr)NULL;
            }
            else {
                pWin = pWin->nextSib;
            }
        }
        rep.dstX = (INT16)(x - pDst->drawable.x);
        rep.dstY = (INT16)(y - pDst->drawable.y);
    }

    WriteReplyToClient(client, sizeof(rep), &rep);
    return Success;
}

// GetInputFocus hides foreign focus behind None: you learn whether
// you are focused, never where the focus went
static int
iso_get_input_focus(ClientPtr client)
{
    DeviceIntPtr kbd = PickKeyboard(client);
    xGetInputFocusReply rep;
    FocusClassPtr focus = kbd->focus;

    REQUEST_SIZE_MATCH(xReq);
    rep = (xGetInputFocusReply) {
        .type = X_Reply,
        .length = 0,
        .sequenceNumber = client->sequence,
        .revertTo = focus->revert
    };
    if (focus->win == NoneWin) {
        rep.focus = None;
    }
    else if (focus->win == PointerRootWin) {
        rep.focus = PointerRoot;
    }
    else if (iso_window_visible(client, focus->win)) {
        rep.focus = focus->win->drawable.id;
    }
    else {
        rep.focus = None;
    }
    WriteReplyToClient(client, sizeof(rep), &rep);
    return Success;
}

// QueryKeymap is the keylogger request - the manager reads the key
// state, everyone else gets the empty map
static int
iso_query_keymap(ClientPtr client)
{
    xQueryKeymapReply rep;
    struct iso_client *ic = iso_client(client);

    REQUEST_SIZE_MATCH(xReq);
    if (ic && (ic->grant_env || ic->grant_mgr)) {
        return ProcQueryKeymap(client);
    }
    memset(&rep, 0, sizeof(rep));
    rep.type = X_Reply;
    rep.sequenceNumber = client->sequence;
    rep.length = 2;
    WriteReplyToClient(client, sizeof(rep), &rep);
    return Success;
}

// SendEvent: a client message may ride the manager channel (ewmh
// requests), synthetic input events are manager only. the lookup
// cloak already blinds the request to peer windows
static int
iso_send_event(ClientPtr client)
{
    Window w = None;
    WindowPtr pWin;
    CARD8 etype;
    int rc;

    REQUEST(xSendEventReq);
    REQUEST_SIZE_MATCH(xSendEventReq);
    etype = *(CARD8 *)&stuff->event;

    // a client message is the ewmh request path and travels for
    // everyone: the destination checks below police synthetic input
    // only. the order matters - a message aimed at the pointer or the
    // focus window is the normal ewmh way and must not look like a
    // synthetic input attempt
    if (etype == ClientMessage) {
        return ProcSendEvent(client);
    }

    if (stuff->destination == PointerWindow ||
        stuff->destination == InputFocus) {
        // targeting whatever holds the pointer or the focus is a
        // manager channel
        return iso_view_all(client) ? ProcSendEvent(client) : BadAccess;
    }

    w = stuff->destination;
    if (w == None) {
        return BadValue;
    }
    rc = dixLookupWindow(&pWin, w, client, DixGetAttrAccess);
    if (rc != Success) {
        return rc;
    }
    if (pWin->parent == NULL && !iso_view_all(client)) {
        // ICCCM 4.1.4 withdrawal of a client-owned window. Do not
        // forward synthetic pointer or keyboard events to the root.
        if (desktop_coords && etype == UnmapNotify && !stuff->propagate &&
            stuff->eventMask == (SubstructureNotifyMask | SubstructureRedirectMask) &&
            stuff->event.u.unmapNotify.event == w &&
            !stuff->event.u.unmapNotify.fromConfigure) {
            WindowPtr own;
            Window id = stuff->event.u.unmapNotify.window;
            if (CLIENT_ID(id) == client->index &&
                dixLookupWindow(&own, id, client, DixGetAttrAccess) == Success &&
                own->drawable.pScreen == pWin->drawable.pScreen)
                return ProcSendEvent(client);
        }
        // synthetic input at the root would land on whoever holds the
        // pointer next
        return BadAccess;
    }
    if (desktop_coords && orig_convert && etype==SelectionNotify) {
        struct conversion *c=conversion_reply(client,pWin);
        int result=ProcSendEvent(client);
        if (c) c->owner=None;
        return result;
    }
    return ProcSendEvent(client);
}

// ChangeWindowAttributes watches the root event mask: the redirect
// holder is the manager, and root input/substructure watches are the
// manager's privilege
static int
iso_change_window_attributes(ClientPtr client)
{
    CARD32 *values, *event_mask = NULL;
    CARD32 evmask = 0;
    WindowPtr pWin;
    Mask forbidden;
    int rc, claim = 0;
    unsigned int bit;

    REQUEST(xChangeWindowAttributesReq);
    REQUEST_AT_LEAST_SIZE(xChangeWindowAttributesReq);

    rc = dixLookupWindow(&pWin, stuff->window, client, DixGetAttrAccess);
    if (rc != Success || pWin->parent != NULL) {
        // foreign and own windows: the plain path, the cloak handles
        // the foreign case
        return orig_change_window_attributes(client);
    }

    // the value list holds one card32 per set bit of the mask in bit
    // order, the event mask lives at its own bit (0x800). the mask
    // constants are bit values and not list indexes - walking them as
    // indexes missed the slot every time and no client ever became
    // the manager
    values = (CARD32 *)(stuff + 1);
    unsigned int maxv =
        (client->req_len * 4 - sizeof(xChangeWindowAttributesReq)) / 4;
    unsigned int seen = 0;
    for (bit = 0; bit < 15; bit++) {
        if (stuff->valueMask & (1u << bit)) {
            if (seen >= maxv) {
                break;
            }
            if ((1u << bit) == CWEventMask) {
                event_mask = values;
                evmask = *values;
                break;
            }
            values++;
            seen++;
        }
    }

    if (stuff->valueMask & CWEventMask) {
        if (evmask & SubstructureRedirectMask) {
            claim = 1;
        }
    }

    if (!claim && !iso_view_all(client)) {
        forbidden = SubstructureNotifyMask | SubstructureRedirectMask |
            ResizeRedirectMask | KeyPressMask | KeyReleaseMask |
            ButtonPressMask | ButtonReleaseMask | EnterWindowMask |
            LeaveWindowMask | PointerMotionMask | PointerMotionHintMask |
            Button1MotionMask | Button2MotionMask | Button3MotionMask |
            Button4MotionMask | Button5MotionMask | ButtonMotionMask |
            KeymapStateMask;
        if (event_mask && (evmask & forbidden)) {
            if (!desktop_coords) {
                iso_log_denial(client, "root event mask");
                return BadAccess;
            }
            // Toolkits subscribe to root properties and input in one
            // request. Keep their allowed events without delivering root input.
            *event_mask = evmask & ~forbidden;
            rc = orig_change_window_attributes(client);
            *event_mask = evmask;
            return rc;
        }
    }

    rc = orig_change_window_attributes(client);
    if (rc != Success) {
        return rc;
    }

    struct iso_client *ic = iso_client(client);
    if (ic && claim) {
        // the redirect holder is the manager, dix already guaranteed
        // the hold is exclusive. the grant sticks to the connection:
        // toolkits reshuffle the root mask behind the wm's back (gdk
        // re selects a plain key and property mask after the claim)
        // and a demotion on that would hand the wm a cloaked view of
        // its own desktop. the claimer already saw the whole tree the
        // moment it took the seat, sticking reveals nothing new
        ic->grant_mgr = 1;
    }
    return Success;
}

// freezing the server is a manager move
static int
iso_grab_server(ClientPtr client)
{
    if (!iso_view_all(client)) {
        REQUEST_SIZE_MATCH(xReq);
        // Desktop tray clients use this around selection queries. Do not
        // give them the power to suspend unrelated clients.
        return desktop_coords ? Success : BadAccess;
    }
    return orig_grab_server(client);
}

static size_t
load_cookies(const char *variable, unsigned char keys[][X12_COOKIE_BYTES],
             size_t capacity)
{
    const char *hex = getenv(variable);
    const size_t key_len = 2 * X12_COOKIE_BYTES;
    size_t len = hex ? strlen(hex) : 0;
    size_t count = 0;
    if (desktop_coords && len && len <= capacity * key_len &&
        len % key_len == 0 && strspn(hex, "0123456789abcdef") == len) {
        count = len / key_len;
        for (size_t i = 0; i < count; i++)
            for (size_t j = 0; j < X12_COOKIE_BYTES; j++)
                sscanf(hex + key_len * i + 2 * j, "%2hhx", &keys[i][j]);
    }
    unsetenv(variable);
    return count;
}

void
x12_isolate_init(void)
{
    desktop_coords = getenv("X12_DESKTOP_COORDS") && !strcmp(getenv("X12_DESKTOP_COORDS"), "1");
    obs_count = load_cookies("X12_CAPTURE_COOKIE", obs_key, 1);
    app_count = load_cookies("X12_APP_COOKIES", app_keys, X12_APP_GROUPS);
    share_count = load_cookies("X12_SHARE_COOKIES", share_keys, X12_APP_GROUPS);
    if (!dixRegisterPrivateKey(&iso_key, PRIVATE_CLIENT, sizeof(struct iso_client)))
        FatalError("X12: cannot allocate client isolation state");
    memset(iso_pp, 0, sizeof(iso_pp));

    orig_convert=NULL;
    if (desktop_coords && dixRegisterPrivateKey(&conversion_key,PRIVATE_WINDOW,
                                                CONVERSION_SLOTS*sizeof(struct conversion))) {
        orig_convert=ProcVector[X_ConvertSelection];
        ProcVector[X_ConvertSelection]=iso_convert;
    }

    XaceRegisterCallback(XACE_RESOURCE_ACCESS, iso_resource, NULL);

    orig_query_tree = ProcVector[X_QueryTree];
    ProcVector[X_QueryTree] = iso_query_tree;

    ProcVector[X_QueryPointer] = iso_query_pointer;
    ProcVector[X_TranslateCoords] = iso_translate_coords;
    ProcVector[X_GetInputFocus] = iso_get_input_focus;
    ProcVector[X_QueryKeymap] = iso_query_keymap;

    orig_send_event = ProcVector[X_SendEvent];
    ProcVector[X_SendEvent] = iso_send_event;

    orig_change_window_attributes = ProcVector[X_ChangeWindowAttributes];
    ProcVector[X_ChangeWindowAttributes] = iso_change_window_attributes;

    orig_grab_server = ProcVector[X_GrabServer];
    ProcVector[X_GrabServer] = iso_grab_server;
}
