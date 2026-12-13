// Point and click in the game's menus.
//
// Every menu page defines the class BkMenuList (in a DoInitAction, only when _global has none) and its Update calls
// MyMenu.ProcessInput() once per frame (while externObject.FERelease is 0). ProcessInput reads the frame's input from
// externObject.FEInputId (1 up, 2 down, 3 left, 4 right, 5 select, 6 back) and moves the focus along the focused
// button's buttonUp / buttonDown / buttonLeft / buttonRight with ChangeFocusButton (sound, MovedCursor, selector).
// The stage is 640x480 (each movie's main timeline header), stretched over the picture in 4:3 and widescreen alike.
//
// The mouse goes through that same input, so every page behaves as it does with the pad:
// - The port gives the pages the cursor: externObject.FEPCMouseOn (1 while the menu mouse is on and the cursor is
//   over the picture), FEPCMouseX / FEPCMouseY (stage units) and FEPCMouseMove (a counter, up when it moved).
// - A wrapper around BkMenuList.prototype.ProcessInput hit-tests the buttons along the four links from the focused
//   one (the button movieClip's box, placed on the stage through its parents; see pcHit). When the cursor has moved onto
//   another button, it sets FEInputId to the step that leads there, one step per frame, until the focus arrives;
//   any real input (keys, pad) cancels that. A cursor at rest never moves the focus, so keys and mouse mix.
// - It reports the focused button in externObject.FEPCMouseState: 1 cursor over it, 2 it has a choice list (a value
//   changed with left / right), 4 cursor on its left half, 8 it has a select action, 32 its box was found; and its
//   stage box in FEPCMouseB0..B3 (xMin, yMin, xMax, yMax; for the log).
// - menu_mouse_update turns clicks into inputs from that state: left click on a button with a select action =
//   select, on a choice row = left / right by the half clicked (select would act as Back on a row without an
//   action); right click = back; each wheel notch = up / down.
// Pages with their own grids (virtual keyboard, map) have no BkMenuList and stay on keys and pad.
#include "fe/menu_mouse.h"

#include "common.h"
#include "d3d/host.h"
#include "fe/apt.h"
#include "fe/vars.h"
#include "input/bindings.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

using namespace apt;
using Emit = std::function<void(Asm &)>;

// ---- small assembly helpers (function2 flags 0x129: register 1 = this, register 2 = _global) ----
Emit S(const char *s) { return [s](Asm &a) { a.push(Value::S(s)); }; }
Emit I(int n) { return [n](Asm &a) { a.push(Value::I(n)); }; }
Emit var(const char *name) { return [name](Asm &a) { a.push(Value::S(name)).get_var(); }; }
Emit member(Emit obj, const char *m) { return [obj, m](Asm &a) { obj(a); a.push(Value::S(m)).get_member(); }; }
Emit self(const char *m) { return [m](Asm &a) { a.push(Value::R(1)).push(Value::S(m)).get_member(); }; }
Emit ext(const char *m) { return [m](Asm &a) { a.push(Value::R(2)).push(Value::S("externObject")).get_member().push(Value::S(m)).get_member(); }; }

void set_var(Asm &a, const char *name, const Emit &v)
{
    a.push(Value::S(name));
    v(a);
    a.set_var();
}
void set_member(Asm &a, const Emit &obj, const char *m, const Emit &v)
{
    obj(a);
    a.push(Value::S(m));
    v(a);
    a.set_member();
}
void set_self(Asm &a, const char *m, const Emit &v) { set_member(a, [](Asm &g) { g.push(Value::R(1)); }, m, v); }
void set_ext(Asm &a, const char *m, const Emit &v)
{
    set_member(a, [](Asm &g) { g.push(Value::R(2)).push(Value::S("externObject")).get_member(); }, m, v);
}
// obj.method(args...), result left on the stack
Emit method(Emit obj, const char *m, std::vector<Emit> args)
{
    return [obj, m, args](Asm &a) {
        for (auto it = args.rbegin(); it != args.rend(); ++it) (*it)(a);
        a.push(Value::I((int)args.size()));
        obj(a);
        a.push(Value::S(m)).call_method();
    };
}
Emit is_undefined(Emit v) { return [v](Asm &a) { v(a); a.push(Value::U()).equals2(); }; }
Emit lt(Emit x, Emit y) { return [x, y](Asm &a) { x(a); y(a); a.op(0x48); }; } // x < y (Less2)
Emit is_defined(Emit v) { return [v](Asm &a) { is_undefined(v)(a); a.logical_not(); }; }
// if (cond) { ... }: jumps to the returned mark (land it after the body) when cond is false
size_t skip_unless(Asm &a, const Emit &cond)
{
    cond(a);
    a.logical_not();
    return a.branch(0x9D);
}
// jumps to the returned mark when cond is true
size_t jump_if(Asm &a, const Emit &cond)
{
    cond(a);
    return a.branch(0x9D);
}
void add_to(Asm &a, const char *name, int n) // name = name + n
{
    set_var(a, name, [name, n](Asm &g) { g.push(Value::S(name)).get_var().push(Value::I(n)).add2(); });
}

// Shared methods on the prototype (flags 0x29: register 1 = this), so the code is in each page once:
// - pcHit(): is the cursor (this.pcX, this.pcY, stage units) over clip this.pcC? Apt's hitTest answers but never
//   true for stage points, and getBounds returns the clip's local box whatever the target space (first test,
//   2026-11-08). So: c.getBounds(c), then through the clip and each _parent: p = _x + p * _xscale / 100 (scale 100
//   when the property gives nothing), into this.pcG0..G3 (xMin, yMin, xMax, yMax on the stage); hit with a few
//   units of slack. Returns 1 / 0; this.pcOk = 1 if the box was found.
void emit_hit_fn(Asm &a)
{
    for (const char *l : {"c", "bb", "p", "n", "sx", "sy", "x0", "y0", "x1", "y1", "h"}) a.push(Value::S(l)).define_local2();
    set_var(a, "h", I(0));
    set_self(a, "pcOk", I(0));
    set_var(a, "c", self("pcC"));
    std::vector<size_t> out;
    out.push_back(jump_if(a, is_undefined(var("c"))));
    set_var(a, "bb", method(var("c"), "getBounds", {var("c")}));
    out.push_back(jump_if(a, is_undefined(var("bb"))));
    out.push_back(jump_if(a, is_undefined(member(var("bb"), "xMin"))));
    set_var(a, "x0", member(var("bb"), "xMin"));
    set_var(a, "y0", member(var("bb"), "yMin"));
    set_var(a, "x1", member(var("bb"), "xMax"));
    set_var(a, "y1", member(var("bb"), "yMax"));
    set_var(a, "p", var("c"));
    set_var(a, "n", I(0));
    size_t loop = a.here();
    std::vector<size_t> top;
    top.push_back(jump_if(a, is_undefined(var("p"))));
    top.push_back(jump_if(a, lt(I(16), var("n"))));
    for (const char *sc : {"sx", "sy"}) {
        set_var(a, sc, member(var("p"), sc[1] == 'x' ? "_xscale" : "_yscale"));
        size_t has = jump_if(a, is_defined(var(sc)));
        set_var(a, sc, I(100));
        a.land(has);
    }
    // v = p._x + v * sx / 100 (the same for y with _y and sy)
    auto place = [&](const char *v, const char *pos, const char *sc) {
        set_var(a, v, [v, pos, sc](Asm &g) {
            member(var("p"), pos)(g);
            var(v)(g);
            var(sc)(g);
            g.op(0x0C).push(Value::I(100)).op(0x0D).add2(); // Multiply, Divide
        });
    };
    size_t no_x = jump_if(a, is_undefined(member(var("p"), "_x")));
    place("x0", "_x", "sx");
    place("x1", "_x", "sx");
    place("y0", "_y", "sy");
    place("y1", "_y", "sy");
    a.land(no_x);
    set_var(a, "p", member(var("p"), "_parent"));
    add_to(a, "n", 1);
    a.branch_back(0x99, loop);
    for (size_t t : top) a.land(t);
    set_self(a, "pcOk", I(1));
    set_self(a, "pcG0", var("x0"));
    set_self(a, "pcG1", var("y0"));
    set_self(a, "pcG2", var("x1"));
    set_self(a, "pcG3", var("y1"));
    // inside unless x < x0 - 3, x1 + 3 < x, y < y0 - 3 or y1 + 3 < y
    auto off = [](const char *v, int d) { return [v, d](Asm &g) { var(v)(g); g.push(Value::I(d)).add2(); }; };
    out.push_back(jump_if(a, lt(self("pcX"), off("x0", -3))));
    out.push_back(jump_if(a, lt(off("x1", 3), self("pcX"))));
    out.push_back(jump_if(a, lt(self("pcY"), off("y0", -3))));
    out.push_back(jump_if(a, lt(off("y1", 3), self("pcY"))));
    set_var(a, "h", I(1));
    for (size_t o : out) a.land(o);
    var("h")(a);
    a.ret();
}

// - pcWalk(): along the focused button's link this.pcL (up to 24 buttons, stopping at the end of the chain or back
//   at the focus), the first button under the cursor; if it is nearer than the best so far (this.pcBn steps, 0 =
//   none), this.pcBn = its distance, this.pcBi = this.pcI (the input id that steps along that link) and
//   this.pcPrev = the button just before it on the way.
Emit call_self(const char *m) { return method([](Asm &g) { g.push(Value::R(1)); }, m, {}); }
void emit_walk_fn(Asm &a)
{
    for (const char *l : {"f", "b", "q", "n", "l"}) a.push(Value::S(l)).define_local2();
    set_var(a, "f", self("mFocusButton"));
    set_var(a, "l", self("pcL"));
    auto next = [](const char *from) { return [from](Asm &g) { var(from)(g); var("l")(g); g.get_member(); }; };
    set_var(a, "b", next("f"));
    set_var(a, "q", var("f"));
    set_var(a, "n", I(1));
    size_t loop = a.here();
    std::vector<size_t> done;
    done.push_back(jump_if(a, is_undefined(var("b"))));
    done.push_back(jump_if(a, [](Asm &g) { var("b")(g); var("f")(g); g.equals2(); }));
    done.push_back(jump_if(a, lt(I(24), var("n"))));
    set_self(a, "pcC", member(var("b"), "movieClip"));
    size_t miss = skip_unless(a, call_self("pcHit"));
    { // found (the nearest along this link): take it if none yet or nearer than another link's
        size_t first = jump_if(a, [](Asm &g) { self("pcBn")(g); g.push(Value::I(0)).equals2(); });
        size_t nearer = jump_if(a, lt(var("n"), self("pcBn")));
        size_t keep = a.branch(0x99);
        a.land(first);
        a.land(nearer);
        set_self(a, "pcBn", var("n"));
        set_self(a, "pcBi", self("pcI"));
        set_self(a, "pcPrev", var("q"));
        a.land(keep);
        done.push_back(a.branch(0x99));
    }
    a.land(miss);
    set_var(a, "q", var("b"));
    set_var(a, "b", next("b"));
    add_to(a, "n", 1);
    a.branch_back(0x99, loop);
    for (size_t d : done) a.land(d);
}

// Typing on the name-entry page (virtualkeyboard): its key buttons are KeyBoardChar objects in the page's arrays
// Chars_TopRow (1-9, 0), Chars_MiddleTop (a-j), Chars_MiddleBottom (k-t), Chars_Bottom (u-z); its KeyPress() types
// the focused key (MyMenu.GetFocusButton), DoSpace() and DONE() are the space and done keys, and Back is its
// BackSpace. The port gives one typed key at a time: FEPCTypeCmd (1 key at FEPCTypeRow 1-4 / FEPCTypeCol, 2 space,
// 3 done) and FEPCTypeSeq (up by one per key); the page answers FEPCTypeAck = the sequence it took. A key in the
// symbols or accents set first goes back to the letters (SetToAlphabet).
void call_page(Asm &a, const char *fn) { a.push(Value::I(0)).push(Value::S(fn)).call_function().pop(); }
void emit_typing(Asm &a)
{
    auto eq = [](Emit x, Emit y) { return [x, y](Asm &g) { x(g); y(g); g.equals2(); }; };
    std::vector<size_t> done;
    set_var(a, "ts", ext("FEPCTypeSeq"));
    done.push_back(jump_if(a, eq(var("ts"), self("pcTypeSeen"))));
    size_t known = skip_unless(a, is_undefined(self("pcTypeSeen"))); // a page's first frame: only take note
    set_self(a, "pcTypeSeen", var("ts"));
    set_ext(a, "FEPCTypeAck", var("ts"));
    done.push_back(a.branch(0x99));
    a.land(known);
    set_self(a, "pcTypeSeen", var("ts"));
    set_ext(a, "FEPCTypeAck", var("ts"));
    done.push_back(jump_if(a, is_undefined(var("Chars_TopRow")))); // not the keyboard page
    set_var(a, "cm", ext("FEPCTypeCmd"));
    for (auto [cmd, fn] : {std::pair<int, const char *>{2, "DoSpace"}, {3, "DONE"}}) {
        size_t other = skip_unless(a, eq(var("cm"), I(cmd)));
        call_page(a, fn);
        done.push_back(a.branch(0x99));
        a.land(other);
    }
    done.push_back(jump_if(a, [eq](Asm &g) { eq(var("cm"), I(1))(g); g.logical_not(); }));
    size_t letters = jump_if(a, eq(var("keysMode"), var("keyMode_ALPHABET")));
    call_page(a, "SetToAlphabet");
    a.land(letters);
    set_var(a, "rw", ext("FEPCTypeRow"));
    set_var(a, "ar", var("Chars_Bottom"));
    for (auto [row, arr] : {std::pair<int, const char *>{1, "Chars_TopRow"}, {2, "Chars_MiddleTop"}, {3, "Chars_MiddleBottom"}}) {
        size_t other = skip_unless(a, eq(var("rw"), I(row)));
        set_var(a, "ar", var(arr));
        a.land(other);
    }
    set_var(a, "k", [](Asm &g) { var("ar")(g); ext("FEPCTypeCol")(g); g.get_member(); });
    done.push_back(jump_if(a, is_undefined(var("k"))));
    method([](Asm &g) { g.push(Value::R(1)); }, "ChangeFocusButton", {var("k")})(a);
    a.pop();
    call_page(a, "KeyPress");
    for (size_t d : done) a.land(d);
}

// The wrapper (flags 0x129: register 1 = this, register 2 = _global): mouse first, then the page's own ProcessInput.
void emit_process_input(Asm &a)
{
    for (const char *l : {"f", "x", "y", "st", "mv", "ts", "k", "ar", "cm", "rw"}) a.push(Value::S(l)).define_local2();
    set_var(a, "st", I(0));
    emit_typing(a);
    std::vector<size_t> to_call;
    to_call.push_back(skip_unless(a, [](Asm &g) { ext("FEPCMouseOn")(g); g.push(Value::I(1)).equals2(); }));
    set_var(a, "f", self("mFocusButton"));
    to_call.push_back(jump_if(a, is_undefined(var("f"))));
    set_var(a, "x", ext("FEPCMouseX"));
    set_var(a, "y", ext("FEPCMouseY"));
    set_self(a, "pcX", var("x"));
    set_self(a, "pcY", var("y"));
    // moved since the last frame? (the first frame of a page only takes note: a cursor at rest moves nothing)
    size_t seen = skip_unless(a, is_undefined(self("pcSeen")));
    set_self(a, "pcSeen", ext("FEPCMouseMove"));
    a.land(seen);
    set_var(a, "mv", [](Asm &g) { ext("FEPCMouseMove")(g); self("pcSeen")(g); g.equals2().logical_not(); });
    set_self(a, "pcSeen", ext("FEPCMouseMove"));
    // a real input this frame wins and ends any walk toward the cursor
    size_t no_input = skip_unless(a, [](Asm &g) { ext("FEInputId")(g); g.push(Value::I(0)).equals2().logical_not(); });
    set_self(a, "pcLeft", I(0));
    to_call.push_back(a.branch(0x99));
    a.land(no_input);

    set_self(a, "pcC", member(var("f"), "movieClip"));
    size_t not_over = skip_unless(a, call_self("pcHit"));
    add_to(a, "st", 1);
    set_self(a, "pcLeft", I(0));
    size_t steered = a.branch(0x99);
    a.land(not_over);
    size_t still = skip_unless(a, var("mv"));
    set_self(a, "pcBn", I(0));
    set_self(a, "pcBi", I(0));
    const std::pair<const char *, int> links[] = {{"buttonDown", 2}, {"buttonUp", 1}, {"buttonRight", 4}, {"buttonLeft", 3}};
    for (const auto &[link, id] : links) {
        set_self(a, "pcL", S(link));
        set_self(a, "pcI", I(id));
        call_self("pcWalk")(a);
        a.pop();
    }
    size_t none = skip_unless(a, [](Asm &g) { self("pcBn")(g); g.push(Value::I(0)).equals2().logical_not(); });
    size_t one_away = jump_if(a, lt(self("pcBn"), I(2)));
    method([](Asm &g) { g.push(Value::R(1)); }, "ChangeFocusButton", {self("pcPrev")})(a);
    a.pop();
    a.land(one_away);
    set_self(a, "pcLeft", I(1));
    set_self(a, "pcDir", self("pcBi"));
    a.land(none);
    a.land(still);
    size_t idle = skip_unless(a, lt(I(0), self("pcLeft"))); // the last step, as a real input
    set_ext(a, "FEInputId", self("pcDir"));
    set_self(a, "pcLeft", [](Asm &g) { self("pcLeft")(g); g.push(Value::I(1)).op(0x0B); }); // Subtract
    a.land(idle);
    a.land(steered);

    // the focused button, for clicks and the log
    size_t no_choice = jump_if(a, is_undefined(member(var("f"), "mChoiceList")));
    add_to(a, "st", 2);
    a.land(no_choice);
    {
        std::vector<size_t> has;
        for (const char *act : {"actionSelectGameCode", "actionSelectPage", "actionSelectFunction"})
            has.push_back(jump_if(a, is_defined(member(var("f"), act)))); // any of them: to the add
        size_t skip = a.branch(0x99);
        for (size_t h : has) a.land(h);
        add_to(a, "st", 8);
        a.land(skip);
    }
    // the focus's stage box from pcHit (it ran on the focus this frame, unless the walk moved on)
    set_self(a, "pcC", member(var("f"), "movieClip"));
    call_self("pcHit")(a);
    a.pop();
    size_t no_box = skip_unless(a, [](Asm &g) { self("pcOk")(g); g.push(Value::I(1)).equals2(); });
    add_to(a, "st", 32);
    size_t right = skip_unless(a, lt(var("x"), [](Asm &g) {
                               self("pcG0")(g);
                               self("pcG2")(g);
                               g.add2().push(Value::I(2)).op(0x0D); // Divide
                           }));
    add_to(a, "st", 4);
    a.land(right);
    set_ext(a, "FEPCMouseB0", self("pcG0"));
    set_ext(a, "FEPCMouseB1", self("pcG1"));
    set_ext(a, "FEPCMouseB2", self("pcG2"));
    set_ext(a, "FEPCMouseB3", self("pcG3"));
    a.land(no_box);

    for (size_t t : to_call) a.land(t);
    set_ext(a, "FEPCMouseState", var("st"));
    call_self("ProcessInput0")(a);
    a.pop();
}

// ---- the port side ----
int g_move;
float g_last_x = -1, g_last_y = -1;
int g_wheel_pending; // notches not yet given (+ up, - down)
int g_logged_state = -1, g_logs;
std::string g_typed;     // keys typed on the name-entry page, not yet given
int g_type_seq, g_type_wait; // the last sequence given; updates since (the page answers with FEPCTypeAck)
int g_last_b[4] = {INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN};

} // namespace

bool menu_mouse_wanted(const void *data, size_t size)
{
    static const char kName[] = "BkMenuList";
    const char *p = (const char *)data, *end = p + size;
    return std::search(p, end, kName, kName + sizeof kName - 1) != end;
}

void menu_mouse_patch(Movie &mv)
{
    Asm a(mv);
    std::vector<size_t> end;
    // only the page that defined the class wraps it (its own functions on its own prototype), once
    end.push_back(jump_if(a, is_undefined(member(var("_global"), "BkMenuList"))));
    end.push_back(jump_if(a, is_defined(member(member(member(var("_global"), "BkMenuList"), "prototype"), "pcMouse"))));
    set_var(a, "pcMouseP", member(member(var("_global"), "BkMenuList"), "prototype"));
    set_member(a, var("pcMouseP"), "pcMouse", [](Asm &g) { g.push_true(); });
    set_member(a, var("pcMouseP"), "ProcessInput0", member(var("pcMouseP"), "ProcessInput"));
    set_member(a, var("pcMouseP"), "pcHit", [](Asm &g) { g.function2("", emit_hit_fn, 0x29, 4); });
    set_member(a, var("pcMouseP"), "pcWalk", [](Asm &g) { g.function2("", emit_walk_fn, 0x29, 4); });
    set_member(a, var("pcMouseP"), "ProcessInput", [](Asm &g) { g.function2("", emit_process_input, 0x129, 4); });
    for (size_t e : end) a.land(e);
    // after the frame's class definitions and the page's own script
    mv.append_control(mv.main, 0, mv.do_action(a.finish()));
}

void menu_mouse_update()
{
    static bool s_init;
    if (!s_init) { // registered once, so the pages always find them
        for (const char *n : {"FEPCMouseOn", "FEPCMouseX", "FEPCMouseY", "FEPCMouseMove", "FEPCMouseState", "FEPCMouseB0",
                              "FEPCMouseB1", "FEPCMouseB2", "FEPCMouseB3", "FEPCTypeCmd", "FEPCTypeRow", "FEPCTypeCol",
                              "FEPCTypeSeq", "FEPCTypeAck"})
            fe_int_set(n, 0);
        s_init = true;
    }
    // typed keys (the window collects them while the name-entry page is up): one at a time, the next once the page
    // took the last (or after 15 updates without an answer)
    char typed[32];
    int nt = host3d::menu_typed(typed, sizeof typed);
    if (!host3d::menu_typing()) g_typed.clear();
    else g_typed.append(typed, nt);
    if (!g_typed.empty() && (fe_int_get("FEPCTypeAck", 0) == g_type_seq || ++g_type_wait > 15)) {
        char ch = g_typed[0];
        g_typed.erase(0, 1);
        int cmd = 0, row = 0, col = 0;
        if (ch >= '1' && ch <= '9') cmd = 1, row = 1, col = ch - '1';
        else if (ch == '0') cmd = 1, row = 1, col = 9;
        else if ((ch | 0x20) >= 'a' && (ch | 0x20) <= 'z') {
            int i = (ch | 0x20) - 'a';
            cmd = 1, row = 2 + i / 10, col = i % 10;
        } else if (ch == ' ') cmd = 2;
        else if (ch == '\r') cmd = 3;
        if (cmd) {
            fe_int_set("FEPCTypeCmd", cmd);
            fe_int_set("FEPCTypeRow", row);
            fe_int_set("FEPCTypeCol", col);
            fe_int_set("FEPCTypeSeq", ++g_type_seq);
            g_type_wait = 0;
        }
    }

    float x, y;
    bool on = host3d::menu_mouse() && host3d::cursor_stage(&x, &y);
    fe_int_set("FEPCMouseOn", on ? 1 : 0);
    int left = 0, right = 0, wheel = 0;
    host3d::menu_mouse_take(&left, &right, &wheel);
    if (!host3d::menu_mouse()) {
        g_wheel_pending = 0;
        return;
    }
    if (on) {
        if (fabsf(x - g_last_x) >= 1.0f || fabsf(y - g_last_y) >= 1.0f) {
            g_last_x = x;
            g_last_y = y;
            fe_int_set("FEPCMouseMove", ++g_move);
        }
        fe_int_set("FEPCMouseX", (int)x);
        fe_int_set("FEPCMouseY", (int)y);
    }
    int state = fe_int_get("FEPCMouseState", 0);
    if (g_logs < 200) { // what the pages report: hit-testing works, and the focused button's box in stage units
        int b[4];
        for (int i = 0; i < 4; i++) b[i] = fe_int_get(("FEPCMouseB" + std::to_string(i)).c_str(), 0);
        if ((state & 33) != (g_logged_state & 33) || memcmp(b, g_last_b, sizeof b) != 0) {
            logf("[menu mouse] focused button on stage %d,%d - %d,%d%s; cursor %.0f,%.0f%s", b[0], b[1], b[2], b[3],
                 state & 32 ? "" : " (no box)", g_last_x, g_last_y, state & 1 ? " (over it)" : "");
            memcpy(g_last_b, b, sizeof b);
            g_logged_state = state;
            g_logs++;
        }
    }
    int input = 0;
    if (right) input = 6; // back
    else if (left && on && (state & 1)) {
        if (state & 8) input = 5;                   // select
        else if (state & 2) input = state & 4 ? 3 : 4; // a choice: the half clicked
        if (g_logs < 200) {
            logf("[menu mouse] click: %s", input == 5 ? "select" : input == 3 ? "left" : input == 4 ? "right" : "nothing to do");
            g_logs++;
        }
    }
    g_wheel_pending = std::clamp(g_wheel_pending + wheel, -4, 4);
    if (!input && g_wheel_pending) { // one notch per update
        input = g_wheel_pending > 0 ? 1 : 2;
        g_wheel_pending += g_wheel_pending > 0 ? -1 : 1;
    }
    if (input) bindings::inject_menu_input(input);
}
