/* xeneva.graphics.Event -- what Window.poll() gives: x, y in the window */

package xeneva.graphics;

public final class Event {
	public static final int MOUSE = 1, LEAVE = 2, KEY = 3, CLOSED = 4;

	public final int type, x, y, buttons, key;

	Event(int type, int x, int y, int buttons, int key) {
		this.type = type;
		this.x = x;
		this.y = y;
		this.buttons = buttons;
		this.key = key;
	}

	public boolean leftDown() {
		return (buttons & 1) != 0;
	}
}
