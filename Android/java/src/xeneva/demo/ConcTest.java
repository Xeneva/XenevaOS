/*
 * ConcTest -- Java concurrency under the garbage collector, as apps use it:
 * a cached thread pool (SynchronousQueue hand-offs: threads park and unpark
 * through futexes, are created and retire), producers submitting from
 * several threads, and allocation churn keeping the GC busy. Every task
 * must run exactly once and every checksum must hold.
 *
 *   artrun.elf xeneva.demo.ConcTest [seconds]
 */

package xeneva.demo;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;

public final class ConcTest {
	static final AtomicLong ran = new AtomicLong(), sum = new AtomicLong(), bad = new AtomicLong();

	/* a task whose result is checkable: builds a small structure, sums it */
	static long work(int seed) {
		List<int[]> l = new ArrayList<>();
		long s = 0;
		for (int i = 0; i < 16; i++) {
			int[] a = new int[32 + (seed & 31)];
			for (int k = 0; k < a.length; k++)
				a[k] = seed + i * k;
			l.add(a);
		}
		for (int[] a : l)
			for (int v : a)
				s += v;
		return s;
	}

	static long expect(int seed) {
		long s = 0;
		int n = 32 + (seed & 31);
		for (int i = 0; i < 16; i++)
			for (int k = 0; k < n; k++)
				s += seed + (long) i * k;
		return s;
	}

	public static void main(String[] args) throws Exception {
		int seconds = args.length > 0 ? Integer.parseInt(args[0]) : 40;
		final ExecutorService pool = new java.util.concurrent.ThreadPoolExecutor(0, 64, 200, TimeUnit.MILLISECONDS,
																				 new SynchronousQueue<Runnable>());
		final long end = System.currentTimeMillis() + seconds * 1000L;
		final AtomicLong submitted = new AtomicLong();
		Thread[] producers = new Thread[4];
		for (int p = 0; p < producers.length; p++) {
			final int id = p;
			producers[p] = new Thread(() -> {
				int seed = id * 1000003;
				while (System.currentTimeMillis() < end) {
					final int s = seed++;
					try {
						pool.execute(() -> {
							long r = work(s);
							if (r != expect(s))
								bad.incrementAndGet();
							ran.incrementAndGet();
						});
						submitted.incrementAndGet();
					} catch (java.util.concurrent.RejectedExecutionException e) {
						Thread.yield();
					}
					if ((seed & 63) == 0) {
						try {
							Thread.sleep(1);
						} catch (InterruptedException e) {
						}
					}
				}
			}, "producer-" + p);
			producers[p].start();
		}
		/* garbage, and some long-lived structures the GC has to move */
		List<Object> keep = new ArrayList<>();
		long churn = 0;
		while (System.currentTimeMillis() < end) {
			Object[] junk = new Object[256];
			for (int i = 0; i < junk.length; i++)
				junk[i] = new StringBuilder("x").append(i).toString();
			if ((churn++ & 15) == 0) {
				keep.add(junk);
				if (keep.size() > 64)
					keep.remove(0);
			}
			for (int i = 0; i < keep.size(); i++) {
				Object[] k = (Object[]) keep.get(i);
				for (int j = 0; j < k.length; j++)
					if (!("x" + j).equals(k[j]))
						bad.incrementAndGet();
			}
			System.out.println("[conc] submitted " + submitted.get() + " ran " + ran.get() + " bad " + bad.get()
							   + " threads " + ((java.util.concurrent.ThreadPoolExecutor) pool).getPoolSize());
			Thread.sleep(500);
		}
		for (Thread t : producers)
			t.join();
		pool.shutdown();
		pool.awaitTermination(30, TimeUnit.SECONDS);
		boolean ok = bad.get() == 0 && ran.get() == submitted.get();
		System.out.println("[conc] done: submitted " + submitted.get() + " ran " + ran.get() + " bad " + bad.get()
						   + (ok ? " -- PASS" : " -- FAIL"));
	}
}
