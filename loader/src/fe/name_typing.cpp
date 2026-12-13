// Typing on the name-entry page (FEMain virtualkeyboard): letters, digits, space and Enter on the keyboard press the
// page's own keys, so a profile name can be typed instead of picked key by key.
//
// The page's key buttons are KeyBoardChar objects (extends BkMenuButton) in its arrays Chars_TopRow (1-9, 0),
// Chars_MiddleTop (a-j), Chars_MiddleBottom (k-t) and Chars_Bottom (u-z); its KeyPress() types the focused key
// (MyMenu.GetFocusButton()), DoSpace() and DONE() are the space and done keys, SetToAlphabet() shows the letters
// again (keysMode / keyMode_ALPHABET: the set shown), and Back is its BackSpace (SetFunctionBack). The port gives one
// key at a time in externObject.FEPCTypeCmd (1 a key at FEPCTypeRow 1-4 / FEPCTypeCol, 2 space, 3 done) and
// FEPCTypeSeq (up by one per key); the page answers FEPCTypeAck = the sequence it took. The window keeps the
// characters typed while the page is up (d3d/host.cpp WM_CHAR; input/bindings.cpp turns it on and keeps WASD, Space
// and Enter out of the menu keys there).
//
// The page's per-frame Update (by then the ring report's wrapper, fe/pages.cpp add_ring_report) is kept in
// pcTypeUpdate0 and called first by a new Update that then takes the key.
#include "fe/name_typing.h"

#include "common.h"
#include "d3d/host.h"
#include "fe/apt.h"
#include "fe/vars.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace apt;
using Emit = std::function<void(Asm &)>;

// flags 0x129: register 1 = this (the page's timeline), register 2 = _global
Emit I(int n) { return [n](Asm &a) { a.push(Value::I(n)); }; }
Emit var(const char *name) { return [name](Asm &a) { a.push(Value::S(name)).get_var(); }; }
Emit self(const char *m) { return [m](Asm &a) { a.push(Value::R(1)).push(Value::S(m)).get_member(); }; }
Emit ext(const char *m)
{
    return [m](Asm &a) { a.push(Value::R(2)).push(Value::S("externObject")).get_member().push(Value::S(m)).get_member(); };
}
Emit eq(Emit x, Emit y) { return [x, y](Asm &a) { x(a); y(a); a.equals2(); }; }
Emit is_undefined(Emit v) { return [v](Asm &a) { v(a); a.push(Value::U()).equals2(); }; }

void set_var(Asm &a, const char *name, const Emit &v)
{
    a.push(Value::S(name));
    v(a);
    a.set_var();
}
void set_self(Asm &a, const char *m, const Emit &v)
{
    a.push(Value::R(1)).push(Value::S(m));
    v(a);
    a.set_member();
}
void set_ext(Asm &a, const char *m, const Emit &v)
{
    a.push(Value::R(2)).push(Value::S("externObject")).get_member().push(Value::S(m));
    v(a);
    a.set_member();
}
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
void call_page(Asm &a, const char *fn) { a.push(Value::I(0)).push(Value::S(fn)).call_function().pop(); }

void emit_typing(Asm &a)
{
    for (const char *l : {"ts", "k", "ar", "cm", "rw"}) a.push(Value::S(l)).define_local2();
    std::vector<size_t> done;
    set_var(a, "ts", ext("FEPCTypeSeq"));
    done.push_back(jump_if(a, eq(var("ts"), self("pcTypeSeen"))));
    size_t known = skip_unless(a, is_undefined(self("pcTypeSeen"))); // the page's first frame: only take note
    set_self(a, "pcTypeSeen", var("ts"));
    set_ext(a, "FEPCTypeAck", var("ts"));
    done.push_back(a.branch(0x99));
    a.land(known);
    set_self(a, "pcTypeSeen", var("ts"));
    set_ext(a, "FEPCTypeAck", var("ts"));
    done.push_back(jump_if(a, is_undefined(var("Chars_TopRow")))); // not laid out as expected: nothing to press
    set_var(a, "cm", ext("FEPCTypeCmd"));
    for (auto [cmd, fn] : {std::pair<int, const char *>{2, "DoSpace"}, {3, "DONE"}}) {
        size_t other = skip_unless(a, eq(var("cm"), I(cmd)));
        call_page(a, fn);
        done.push_back(a.branch(0x99));
        a.land(other);
    }
    done.push_back(jump_if(a, [](Asm &g) { eq(var("cm"), I(1))(g); g.logical_not(); }));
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
    // MyMenu.ChangeFocusButton(k), then the page types the focused key
    var("k")(a);
    a.push(Value::I(1));
    var("MyMenu")(a);
    a.push(Value::S("ChangeFocusButton")).call_method().pop();
    call_page(a, "KeyPress");
    for (size_t d : done) a.land(d);
}

std::string g_typed;          // keys typed on the page, not yet given
int g_type_seq, g_type_wait;  // the last sequence given; updates since (the page answers with FEPCTypeAck)

} // namespace

void name_typing_patch(Movie &mv)
{
    Asm a(mv);
    size_t no_update = jump_if(a, is_undefined(var("Update")));
    set_var(a, "pcTypeUpdate0", var("Update"));
    a.function2(
        "Update",
        [](Asm &f) {
            call_page(f, "pcTypeUpdate0");
            emit_typing(f);
        },
        0x129, 4);
    a.land(no_update);
    // after the page's script and the ring report's Update (both earlier in frame 0)
    mv.append_control(mv.main, 0, mv.do_action(a.finish()));
}

void name_typing_update()
{
    static bool s_init;
    if (!s_init) { // registered once, so the page always finds them
        for (const char *n : {"FEPCTypeCmd", "FEPCTypeRow", "FEPCTypeCol", "FEPCTypeSeq", "FEPCTypeAck"}) fe_int_set(n, 0);
        s_init = true;
    }
    // one key at a time, the next once the page took the last (or after 15 updates without an answer)
    char typed[32];
    int nt = host3d::menu_typed(typed, sizeof typed);
    if (!host3d::menu_typing()) g_typed.clear();
    else g_typed.append(typed, nt);
    if (g_typed.empty() || (fe_int_get("FEPCTypeAck") != g_type_seq && ++g_type_wait <= 15)) return;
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
    if (!cmd) return;
    fe_int_set("FEPCTypeCmd", cmd);
    fe_int_set("FEPCTypeRow", row);
    fe_int_set("FEPCTypeCol", col);
    fe_int_set("FEPCTypeSeq", ++g_type_seq);
    g_type_wait = 0;
}
