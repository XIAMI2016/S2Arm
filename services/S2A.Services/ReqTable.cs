using System;
using System.Collections.Generic;

namespace S2A.Services
{
    // 即时存档请求日志的条目表（维护者 11-19：大小跟「此刻活着的服务对象」走，跟游戏玩了多久无关）。
    //   请求日志只为恢复时重建服务的状态：一个对象（会话 / 域对象）关掉、而且没有还活着的子对象时，发给它的请求、建它的那条、关它的那条一起删——
    //   文件开关、取服务又关、套接字开关这类按构造就收住，不靠逐个列表。删一条请求前问原生层它建的句柄还有没有活着的（活着的要靠重放这条建，不能删），
    //   删了让原生层把它建 / 关句柄的两条日志一起删（runtime/src/thread.c s2a_snap_seq_live / s2a_snap_hlog_forget）。
    //   条目按序号存、存档时按序号写出（每条带一份元数据，恢复局读回来接着按同一口径收）
    internal sealed class ReqTable
    {
        internal readonly record struct Key(ulong Cookie, int Obj);

        // Uses：这条消息里递的句柄（原生层建它的那条日志编号，删这条时解钉）；Deps：建那些句柄的请求（它们被这条钉住）；Creator：这条建过对象
        // Refs：这条消息里作为入参递进来的域对象（CMIF 域消息的 input objects，如推给小程序的 IStorage）——重放这条时得查得到它们，
        //   所以它们（建它的、发给它的、关它的）在这条之前不收；RefBy：被几条还留着的请求这样递过
        private sealed class Ent { public byte[] Data; public Key Target; public readonly List<Key> Created = new(); public readonly List<uint> Uses = new(); public readonly List<int> Deps = new(); public readonly List<Key> Refs = new(); public bool Creator; }
        private sealed class Obj { public int Creator = -1; public Key Parent; public bool HasParent; public readonly HashSet<int> Seqs = new(); public readonly HashSet<Key> Children = new(); public bool Closed; public int LateCloses; public int RefBy; }

        private readonly SortedDictionary<int, Ent> _ents = new();
        private readonly Dictionary<Key, Obj> _objs = new();
        public Func<int, bool> HasLiveHandles = _ => false;
        public Action<uint> Unuse = _ => { };
        private readonly Dictionary<int, int> _pins = new();   // 序号 → 被几条留着的请求递过它建的句柄（钉住的不删）
        private bool Blocked(int seq) => HasLiveHandles(seq) || _pins.ContainsKey(seq);
        public Action<int> Forget = _ => { };
        public Action<Key> Gone = _ => { };
        public bool Collecting = true;        // 单测负对照用：关掉就不收（日志随请求次数涨）   // 一个对象从表里收掉了（按键覆盖的那几张表跟着删它的条目）
        public long Bytes { get; private set; }
        public int Count => _ents.Count;

        // 克隆出来的会话和原会话共用一个域：域对象（对象号非 0）一律记在最早那个会话名下，从哪个会话建、发、关都是同一个对象
        private readonly Dictionary<ulong, ulong> _root = new();              // 克隆会话 → 域的最早会话
        private readonly Dictionary<ulong, HashSet<ulong>> _group = new();    // 域的最早会话 → 还开着的会话（只记克隆过的）
        private ulong RootOf(ulong c) => _root.TryGetValue(c, out ulong r) ? r : c;
        public Key Canon(Key k) => k.Obj != 0 ? new Key(RootOf(k.Cookie), k.Obj) : k;
        public void Cloned(ulong clone, ulong of)
        {
            ulong r = RootOf(of); _root[clone] = r;
            if (!_group.TryGetValue(r, out HashSet<ulong> g)) _group[r] = g = new HashSet<ulong> { of };
            g.Add(clone);
        }

        private Obj O(Key k) { if (!_objs.TryGetValue(k, out Obj o)) _objs[k] = o = new Obj(); return o; }

        public void Add(int seq, byte[] data, Key target)
        {
            target = Canon(target);
            if (_ents.TryGetValue(seq, out Ent old)) { Bytes -= old.Data.Length; old.Data = data; Bytes += data.Length; return; }
            _ents[seq] = new Ent { Data = data, Target = target }; Bytes += data.Length; O(target).Seqs.Add(seq);
        }

        // 同一条请求后面补的记录（交出的域对象号等）接在它的字节后面
        public void Append(int seq, byte[] more)
        {
            if (!_ents.TryGetValue(seq, out Ent e)) return;
            byte[] d = new byte[e.Data.Length + more.Length]; e.Data.CopyTo(d, 0); more.CopyTo(d, e.Data.Length);
            Bytes += more.Length; e.Data = d;
        }

        // 第 seq 条请求建出了对象 child（新会话 / 域对象）
        // restoring：恢复局按元数据接回，不是新建
        public void Created(int seq, Key child, bool restoring = false)
        {
            if (!_ents.TryGetValue(seq, out Ent e)) return;
            child = Canon(child);
            // 同一个域里号还没关就又建出来：原来那个的关闭已经处理完、只是还没记账（另一条线程，号放出来就被重新分走）→ 现在按关了收，迟到的那条关闭只删自己
            if (!restoring && child.Obj != 0 && _objs.TryGetValue(child, out Obj old) && !old.Closed && old.Creator >= 0 && old.Creator != seq)
            {
                int late = old.LateCloses + 1; old.Closed = true; if (Collecting) Collect(child);
                O(child).LateCloses = late;   // 旧对象建过还活着的句柄、这次收不掉时也要记：不记的话迟到的那条关闭会算到新对象头上，把还开着的新对象的建立收走，恢复重放时找不到它（D-YFE6）
            }
            // 号关了、但还被留着的请求当入参递着（收不掉）就又建出来：旧的挪到一个内部键（负号，不会是真对象号）下接着记账，新的用这个号——
            //   不挪的话两个对象记在一起，新对象的建立顶掉旧的，旧的那条建立永远收不掉，新对象关掉时又会把旧的发给它的一起收走
            if (!restoring && child.Obj != 0 && _objs.TryGetValue(child, out Obj held) && held.Closed && held.RefBy > 0) Detach(child, held);
            // 旧快照里同一个号有两条建立：先建的那个在存档前早关了（号是唯一的），是旧版漏收的，不再带
            if (restoring && child.Obj != 0 && _objs.TryGetValue(child, out Obj dup) && dup.Creator >= 0 && dup.Creator != seq && _ents.TryGetValue(dup.Creator, out Ent de))
            {
                de.Created.Remove(child); if (de.Created.Count == 0 && !Blocked(dup.Creator)) Remove(dup.Creator);
            }
            e.Created.Add(child); e.Creator = true;
            Obj o = O(child); o.Creator = seq; o.Parent = e.Target; o.HasParent = true; o.Closed = false;
            O(e.Target).Children.Add(child);
        }

        // 第 seq 条递了句柄（建它的日志编号 uid，建它的请求 creator，-1 = 不是请求建的）：creator 被钉住，第 seq 条删掉时放开
        public void Use(int seq, uint uid, int creator)
        {
            if (!_ents.TryGetValue(seq, out Ent e)) return;
            if (uid != 0) e.Uses.Add(uid);
            if (creator >= 0 && creator != seq) { e.Deps.Add(creator); _pins[creator] = _pins.GetValueOrDefault(creator) + 1; }
        }

        // 第 seq 条把对象 obj 当入参递了（重放它时要查得到 obj）：obj 在第 seq 条收掉之前不收。不认识的对象（建它的没进日志）不管
        public void Ref(int seq, Key obj)
        {
            if (!_ents.TryGetValue(seq, out Ent e)) return;
            obj = Canon(obj); if (obj.Obj == 0 || !_objs.TryGetValue(obj, out Obj o) || o.Creator < 0) return;
            e.Refs.Add(obj); o.RefBy++;
        }

        private int _detached;
        private void Detach(Key k, Obj o)
        {
            var to = new Key(k.Cookie, --_detached);
            _objs.Remove(k); _objs[to] = o;
            foreach (int s in o.Seqs) if (_ents.TryGetValue(s, out Ent e)) e.Target = to;
            if (o.Creator >= 0 && _ents.TryGetValue(o.Creator, out Ent c)) { int i = c.Created.IndexOf(k); if (i >= 0) c.Created[i] = to; }
            if (o.HasParent && _objs.TryGetValue(o.Parent, out Obj p) && p.Children.Remove(k)) p.Children.Add(to);
            foreach (Key ch in o.Children) if (_objs.TryGetValue(ch, out Obj co)) co.Parent = to;
            foreach (Ent e in _ents.Values) for (int i = 0; i < e.Refs.Count; i++) if (e.Refs[i] == k) e.Refs[i] = to;
        }

        // seq：关它的那条请求（已 Add）
        public void Close(Key k, int seq = -1)
        {
            k = Canon(k); Obj o = O(k);
            if (o.LateCloses > 0) { o.LateCloses--; if (seq >= 0) Remove(seq); return; }
            o.Closed = true; if (Collecting) Collect(k);
        }
        public bool Has(int seq) => _ents.ContainsKey(seq);

        public Action<Key, Key> Moved = (_, _) => { };   // 一个对象换了名下的会话（按键覆盖的那几张表跟着换键）

        // 会话离开它的克隆组 → 这个域还有没有别的会话开着。会话号（cookie）关掉后会分给别的会话，所以走的会话不许再留在克隆关系里：
        //   走的是克隆，删它那条；走的是域的最早会话，域对象改记到还开着的另一个会话名下（不然新会话拿到这个号，它的域对象会和旧域的撞在一起）
        public bool LeaveGroup(ulong cookie, out ulong root)
        {
            root = RootOf(cookie);
            if (!_group.TryGetValue(root, out HashSet<ulong> g) || !g.Contains(cookie)) return true;
            g.Remove(cookie); _root.Remove(cookie);
            if (g.Count == 0) { _group.Remove(root); return true; }
            if (cookie != root) return false;
            ulong to = ulong.MaxValue; foreach (ulong c in g) to = Math.Min(to, c);
            _group.Remove(root); _group[to] = g; _root.Remove(to);
            foreach (ulong c in g) if (c != to) _root[c] = to;
            Rehome(root, to); root = to;
            return false;
        }

        private void Rehome(ulong from, ulong to)
        {
            Key M(Key k) => k.Obj != 0 && k.Cookie == from ? new Key(to, k.Obj) : k;
            foreach (Key k in new List<Key>(_objs.Keys))
            {
                Obj o = _objs[k]; o.Parent = M(o.Parent);
                foreach (Key c in new List<Key>(o.Children)) if (M(c) != c) { o.Children.Remove(c); o.Children.Add(M(c)); }
                if (M(k) != k) { _objs.Remove(k); _objs[M(k)] = o; Moved(k, M(k)); }
            }
            foreach (Ent e in _ents.Values)
            {
                e.Target = M(e.Target);
                for (int i = 0; i < e.Created.Count; i++) e.Created[i] = M(e.Created[i]);
                for (int i = 0; i < e.Refs.Count; i++) e.Refs[i] = M(e.Refs[i]);
            }
        }

        // 会话句柄关了：这个会话算关；共用这个域的会话（克隆）全关了，域对象才都算关
        public void CloseSession(ulong cookie)
        {
            var keys = new List<Key>(); bool last = LeaveGroup(cookie, out ulong root);
            foreach (Key k in _objs.Keys) if (k.Obj == 0 ? k.Cookie == cookie : last && k.Cookie == root) keys.Add(k);
            foreach (Key k in keys) if (_objs.TryGetValue(k, out Obj o)) o.Closed = true;
            if (Collecting) foreach (Key k in keys) Collect(k);
        }

        private void Remove(int seq)
        {
            if (!_ents.Remove(seq, out Ent e)) return;
            Bytes -= e.Data.Length; if (_objs.TryGetValue(e.Target, out Obj t)) t.Seqs.Remove(seq);
            Forget(seq);
            foreach (uint u in e.Uses) Unuse(u);
            foreach (int d in e.Deps)
            {   // 放开它钉住的：钉数归零后，那条（和它的对象）按原规则能收就收
                int n = _pins.GetValueOrDefault(d) - 1; if (n > 0) { _pins[d] = n; continue; }
                _pins.Remove(d);
                if (!Collecting || !_ents.TryGetValue(d, out Ent de)) continue;
                if (de.Creator && de.Created.Count == 0 && !HasLiveHandles(d)) { Remove(d); continue; }   // 建的对象早收了、只因被钉才留着的
                Collect(de.Target);
            }
            foreach (Key r in e.Refs)
                if (_objs.TryGetValue(r, out Obj ro) && --ro.RefBy == 0 && Collecting) Collect(r);   // 最后一条递它的收了：已关的它现在能收
        }

        private void Collect(Key k)
        {
            if (!_objs.TryGetValue(k, out Obj o) || !o.Closed || o.Children.Count > 0 || o.RefBy > 0) return;
            foreach (int s in o.Seqs) if (Blocked(s)) return;   // 发给它的请求建过还活着的句柄：这些请求得留着，对象也留着
            foreach (int s in new List<int>(o.Seqs)) Remove(s);
            _objs.Remove(k); Gone(k);
            if (o.HasParent && _objs.TryGetValue(o.Parent, out Obj p)) p.Children.Remove(k);
            if (o.Creator >= 0 && _ents.TryGetValue(o.Creator, out Ent c))
            {
                c.Created.Remove(k);
                if (c.Created.Count == 0 && !Blocked(o.Creator)) Remove(o.Creator);   // 建它的那条只建了它（或建的都收了）：一起删
            }
            if (o.HasParent) Collect(o.Parent);   // 父对象先关了、在等子对象收完的：现在能收了
        }

        public IEnumerable<KeyValuePair<int, byte[]>> InOrder() { foreach (var kv in _ents) yield return new(kv.Key, kv.Value.Data); }

        // 元数据（恢复局读回来接着收）：每条 序号、目标、建出的对象；每个对象 是否已关（已关但还收不掉的）
        public void WriteMeta(System.IO.BinaryWriter w)
        {
            w.Write(_ents.Count);
            foreach (var kv in _ents)
            {
                w.Write(kv.Key); w.Write(kv.Value.Target.Cookie); w.Write(kv.Value.Target.Obj); w.Write(kv.Value.Created.Count);
                foreach (Key c in kv.Value.Created) { w.Write(c.Cookie); w.Write(c.Obj); }
                w.Write(kv.Value.Uses.Count); foreach (uint u in kv.Value.Uses) w.Write(u);
                w.Write(kv.Value.Deps.Count); foreach (int d in kv.Value.Deps) w.Write(d);
            }
            var closed = new List<Key>(); foreach (var kv in _objs) if (kv.Value.Closed) closed.Add(kv.Key);
            w.Write(closed.Count); foreach (Key k in closed) { w.Write(k.Cookie); w.Write(k.Obj); }
            // 克隆关系（旧快照没有这一段；旧版读到上面就停）
            w.Write(_root.Count); foreach (var kv in _root) { w.Write(kv.Key); w.Write(kv.Value); }
            w.Write(_group.Count); foreach (var kv in _group) { w.Write(kv.Key); w.Write(kv.Value.Count); foreach (ulong c in kv.Value) w.Write(c); }
            // 入参递的域对象（旧快照没有这一段；旧版读完克隆关系就停）：每条 序号、个数、（会话、对象号）
            int nr = 0; foreach (Ent e in _ents.Values) if (e.Refs.Count > 0) nr++;
            w.Write(nr);
            foreach (var kv in _ents) if (kv.Value.Refs.Count > 0) { w.Write(kv.Key); w.Write(kv.Value.Refs.Count); foreach (Key r in kv.Value.Refs) { w.Write(r.Cookie); w.Write(r.Obj); } }
        }

        // 恢复局读回入参引用（调用方在 Created 之后、Close 之前逐条 Ref）
        public static List<(int Seq, Key Obj)> ReadRefs(System.IO.BinaryReader r)
        {
            var l = new List<(int, Key)>(); int n = r.ReadInt32();
            for (int i = 0; i < n; i++) { int seq = r.ReadInt32(), m = r.ReadInt32(); for (int j = 0; j < m; j++) l.Add((seq, new Key(r.ReadUInt64(), r.ReadInt32()))); }
            return l;
        }

        // 恢复局接回克隆关系
        public void ReadClones(System.IO.BinaryReader r)
        {
            int n = r.ReadInt32(); for (int i = 0; i < n; i++) { ulong c = r.ReadUInt64(); _root[c] = r.ReadUInt64(); }
            n = r.ReadInt32(); for (int i = 0; i < n; i++) { ulong k = r.ReadUInt64(); int m = r.ReadInt32(); var g = new HashSet<ulong>(); for (int j = 0; j < m; j++) g.Add(r.ReadUInt64()); _group[k] = g; }
            foreach (ulong c in new List<ulong>(_root.Keys)) if (!_group.TryGetValue(_root[c], out HashSet<ulong> g) || !g.Contains(c)) _root.Remove(c);   // 早先存的：克隆已关、关系没删的
        }

        public void Clear() { _ents.Clear(); _objs.Clear(); _pins.Clear(); _root.Clear(); _group.Clear(); Bytes = 0; }
        // 恢复局接回元数据里的句柄依赖（原生层的钉数随句柄日志一起恢复，这里只接条目表这边）
        public void Restore(int seq, List<uint> uses, List<int> deps)
        {
            if (!_ents.TryGetValue(seq, out Ent e)) return;
            e.Uses.AddRange(uses); foreach (int d in deps) { e.Deps.Add(d); _pins[d] = _pins.GetValueOrDefault(d) + 1; }
        }
    }
}
