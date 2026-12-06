/*
 * Hello -- Java on Android's runtime (ART) on XenevaOS: the first program
 * dalvikvm runs (Android/java/build.sh makes /java/hello.dex).
 */

import java.math.BigInteger;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public class Hello {
	public static void main(String[] args) throws Exception {
		System.out.println("[java] Hello from ART on XenevaOS");
		System.out.println("[java] java.vm " + System.getProperty("java.vm.name") + " "
						   + System.getProperty("java.vm.version") + ", os " + System.getProperty("os.name")
						   + " " + System.getProperty("os.version") + " " + System.getProperty("os.arch"));
		System.out.println("[java] processors " + Runtime.getRuntime().availableProcessors() + ", max heap "
						   + (Runtime.getRuntime().maxMemory() >> 20) + " MiB");

		BigInteger f = BigInteger.ONE;
		for (int i = 2; i <= 30; i++)
			f = f.multiply(BigInteger.valueOf(i));
		System.out.println("[java] 30! = " + f);

		Map<String, Integer> words = new HashMap<>();
		for (String w : "the quick brown fox jumps over the lazy dog the end".split(" "))
			words.merge(w, 1, Integer::sum);
		System.out.println("[java] 'the' x" + words.get("the") + ", " + words.size() + " words");

		final List<String> fromThread = new ArrayList<>();
		Thread t = new Thread(() -> fromThread.add("hi from " + Thread.currentThread().getName()), "worker");
		t.start();
		t.join();
		System.out.println("[java] thread said: " + fromThread.get(0));

		try {
			Object o = null;
			o.hashCode();
		} catch (NullPointerException e) {
			System.out.println("[java] caught " + e.getClass().getSimpleName());
		}
		System.out.println("[java] done");
	}
}
