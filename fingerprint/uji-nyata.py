# fpunlock asli + sensor asli; hanya layar kuncinya tiruan (bus sesi pribadi)
import subprocess,os,sys,time,threading
from gi.repository import Gio,GLib
F=Gio.DBusConnectionFlags
S=Gio.DBusConnection.new_for_address_sync(os.environ['DBUS_SESSION_BUS_ADDRESS'],F.AUTHENTICATION_CLIENT|F.MESSAGE_BUS_CONNECTION,None,None)
X=Gio.DBusNodeInfo.new_for_xml('<node><interface name="org.xfce.ScreenSaver"><method name="SetActive"><arg type="b" direction="in"/></method><method name="GetActive"><arg type="b" direction="out"/></method></interface></node>').interfaces[0]
S.register_object('/org/xfce/ScreenSaver',X,lambda b,s,p,i,m,a,inv:inv.return_value(GLib.Variant('(b)',(False,)) if m=='GetActive' else None),None,None)
S.call_sync('org.freedesktop.DBus','/','org.freedesktop.DBus','RequestName',GLib.Variant('(su)',('org.xfce.ScreenSaver',0)),None,0,-1,None)
cx=GLib.MainContext.default()
P=subprocess.Popen([sys.argv[1]],stderr=subprocess.PIPE,text=True,bufsize=1); L=[]
threading.Thread(target=lambda:[L.append((time.time(),l.strip())) for l in P.stderr],daemon=True).start()
def putar(c,t):
    e=time.time()+t
    while time.time()<e and not c(): cx.iteration(False); time.sleep(.01)
    return c()
kunci=lambda v:S.emit_signal(None,'/org/xfce/ScreenSaver','org.xfce.ScreenSaver','ActiveChanged',GLib.Variant('(b)',(v,)))
putar(lambda:False,.3); gagal=0
for jeda in map(float,sys.argv[2:]):
    L.clear(); t=time.time(); R=subprocess.Popen(['sudo','-n','/usr/local/sbin/fpm-ensure'])
    putar(lambda:False,jeda); kunci(True); putar(lambda:R.poll() is not None,30)
    putar(lambda:any('waiting' in x for _,x in L),5); putar(lambda:False,1.5)   # kabar basi / penolakan sempat datang
    w=[a for a,x in L if 'waiting' in x]; pakai=sum('AlreadyInUse' in x for _,x in L); akhir=L[-1][1] if L else '-'
    ok=bool(w) and pakai==0 and 'waiting' in akhir; gagal+=not ok
    print('%s dikunci %.1f dtk setelah reset: siap %.1f dtk, "already claimed" %dx, terakhir: %s'%('OK' if ok else 'GAGAL',jeda,(w[0]-t) if w else -1,pakai,akhir[:60]),flush=True)
    kunci(False); putar(lambda:False,.4)
P.terminate(); P.wait(); print('gagal',gagal)
