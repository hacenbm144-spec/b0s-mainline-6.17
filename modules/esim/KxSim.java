// SPDX-License-Identifier: GPL-2.0
// kxsim: shows the SIM slots as Android sees them and switches SIM 2 between the tray and the built-in eSIM (tsds2). Never prints card numbers.
// app_process -cp kxsim.dex / KxSim status|esim|tray
import java.lang.reflect.*;
import java.util.*;

public class KxSim {
    static Object tm;
    static Object call(Object o, String m) { try { Method x = o.getClass().getMethod(m); x.setAccessible(true); return x.invoke(o); } catch (Throwable t) { return "?"; } }

    static void status() throws Exception {
        Object[] s = (Object[]) tm.getClass().getMethod("getUiccSlotsInfo").invoke(tm);
        if (s == null) { System.out.println("no slot information"); return; }
        for (int i = 0; i < s.length; i++) {
            if (s[i] == null) { System.out.println("physical slot " + i + ": null"); continue; }
            StringBuilder b = new StringBuilder();
            Object p = call(s[i], "getPorts");
            if (p instanceof Collection) for (Object q : (Collection<?>) p) b.append(" [port ").append(call(q, "getPortIndex")).append(" logical ").append(call(q, "getLogicalSlotIndex")).append(" active ").append(call(q, "isActive")).append("]");
            String[] st = {"?", "absent", "present", "error", "restricted"};
            Object c = call(s[i], "getCardStateInfo");
            System.out.println("physical slot " + i + ": eUICC " + call(s[i], "getIsEuicc") + ", card " + (c instanceof Integer && (Integer) c < 5 ? st[(Integer) c] : c) + ", removable " + call(s[i], "isRemovable") + "," + b);
        }
        for (int l = 0; l < 2; l++) System.out.println("SIM " + (l + 1) + " state " + tm.getClass().getMethod("getSimState", int.class).invoke(tm, l) + " (1 absent, 5 ready, 6 not ready)");
        try { System.out.println("mapping " + tm.getClass().getMethod("getSimSlotMapping").invoke(tm)); } catch (Throwable t) { System.out.println("mapping ? " + t.getCause()); }
    }

    static void map(int phys2) throws Exception {
        Class<?> k = Class.forName("android.telephony.UiccSlotMapping");
        Constructor<?> n = k.getConstructor(int.class, int.class, int.class);
        List<Object> l = new ArrayList<>();
        l.add(n.newInstance(0, 0, 0));
        l.add(n.newInstance(0, phys2, 1));
        try { tm.getClass().getMethod("setSimSlotMapping", Collection.class).invoke(tm, l); System.out.println("switch accepted"); }
        catch (InvocationTargetException e) { System.out.println("switch refused: " + e.getCause()); }
    }

    public static void main(String[] a) throws Exception {
        android.os.Looper.prepareMainLooper();
        Class<?> at = Class.forName("android.app.ActivityThread");
        Object t = at.getMethod("systemMain").invoke(null);
        android.content.Context c = (android.content.Context) at.getMethod("getSystemContext").invoke(t);
        Class<?> sm = Class.forName("android.os.TelephonyServiceManager");
        Constructor<?> k = sm.getDeclaredConstructor(); k.setAccessible(true);
        try { Method f = Class.forName("android.telephony.TelephonyFrameworkInitializer").getMethod("setTelephonyServiceManager", sm); f.setAccessible(true); f.invoke(null, k.newInstance()); } catch (InvocationTargetException e) { System.out.println("init: " + e.getCause()); }
        tm = c.getSystemService("phone");
        String w = a.length > 0 ? a[0] : "status";
        if (w.equals("esim")) map(2); else if (w.equals("tray")) map(1);
        if (!w.equals("status")) Thread.sleep(8000);
        status();
        System.exit(0);
    }
}
