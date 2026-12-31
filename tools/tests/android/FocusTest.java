package io.github.qilin1066.captaintoad;

// The game in front again at a touch or a press, while another window keeps the focus (Focus).
public final class FocusTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }
    public static void main(String[] args) {
        Focus focus = new Focus();
        check(!focus.input(), "in front from the start: nothing to tell");
        focus.system(false);
        check(focus.input(), "a panel took the focus, and the player touches the game: told once");
        check(!focus.input(), "and not at every touch");
        focus.system(false);
        check(focus.input(), "another window again: told again");
        focus.system(true);
        check(!focus.input(), "the system gave it back itself");
        System.out.println("FocusTest: passed");
    }
}
