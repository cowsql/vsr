(ns vsr.kv.kill-test
  "Exercise crash controls with ordinary local processes and per-start logs.
   The script never uses a network, io_uring, or the library's store."
  (:require [clojure.java.io :as io]
            [clojure.string :as str]
            [clojure.test :refer [deftest is testing]]
            [jepsen [control :as c] [db :as db] [nemesis :as nemesis]
                    [random :as random] [store :as store] [util :as util]]
            [vsr.kv [db :as servers] [kill :as kill] [nodes :as nodes]])
  (:import (java.io File)
           (java.nio.file Files)
           (java.nio.file.attribute FileAttribute)))

(def script "#!/bin/sh
set -eu
kind=$1
shift
if [ \"$1\" = --durable ]; then
    echo 'durable argv' >&2
    shift
else
    echo 'replicated argv' >&2
fi
n=$1 data=$2
if [ \"$kind\" = recover ] && [ \"$n\" = 1 ]; then
    case $(cat \"$data/../fixture\" 2>/dev/null || :) in
        retry)
            if [ \"${PWD##*/}\" = 1 ]; then
                echo \"kv 1: failed: the engine's payload pool: no more memory can be locked. RLIMIT_MEMLOCK (ulimit -l) is 8192 KiB, for all processes of this user together\" >&2
                exit 1
            fi ;;
        retry-empty)
            if [ \"${PWD##*/}\" = 2 ]; then
                echo \"kv 1: failed: the engine's payload pool: no more memory can be locked. RLIMIT_MEMLOCK (ulimit -l) is 8192 KiB, for all processes of this user together\" >&2
                exit 1
            fi ;;
        retry-forever|sanitizer)
            echo \"kv 1: failed: the replica and its log's buffers: no more memory can be locked. RLIMIT_MEMLOCK (ulimit -l) is 8192 KiB, for all processes of this user together\" >&2
            if [ \"$(cat \"$data/../fixture\")\" = sanitizer ]; then
                echo 'ERROR: AddressSanitizer: bad fixture' >&2
            fi
            exit 1 ;;
        broken)
            echo 'kv 1: failed: the replica: RLIMIT_MEMLOCK mentioned, but not a registration failure' >&2
            exit 1 ;;
    esac
fi
[ ! -f \"$data/log\" ] || echo 'kept original log' >&2
[ \"$kind\" != serve ] || touch \"$data/log\"
trap 'exit 0' TERM
if [ \"$kind\" = serve ]; then
    printf 'kv %s: started over %s, with 1 KiB of locked memory\n' \"$n\" \"$data\" >&2
    if [ ! -f \"$data/../no-founding-normal\" ]; then
        printf 'kv %s: normal, view 0, primary 1, committed 7\n' \"$n\" >&2
    fi
else
    printf 'kv %s: started over %s, with 1 KiB of locked memory\n' \"$n\" \"$data\" >&2
    if [ -f \"$data/../auto-normal\" ]; then
        until [ -f \"$data/../report-normal\" ]; do sleep .02; done
        printf 'kv %s: normal, view 1, primary 2, committed 7\n' \"$n\" >&2
    fi
fi
while [ ! -f \"$data/../exit-now\" ]; do sleep .02; done
exit 137
")

(defn with-group
  ([f] (with-group nil identity f))
  ([durability before f]
   (let [dir (.toFile (Files/createTempDirectory "vsr-kill" (make-array FileAttribute 0)))
         binary (io/file dir "kv-fixture")]
     (try
       (spit binary script)
       (.setExecutable binary true)
       (with-redefs [store/base-dir (.getPath dir), nodes/enter (constantly [])]
         (let [test (cond-> {:name "crash-test", :start-time "now", :nodes nodes/names,
                             :kv (.getPath binary), :faults #{:kill}, :db (servers/servers)}
                      durability (assoc :durability durability))
               control (:crashes (:db test))]
           (try
             ; Real DB setup precedes Jepsen's history clock.
             (before test)
             (doseq [node nodes/names] (kill/found! control test node))
             (util/with-relative-time (f test control))
             (finally
               (doseq [node nodes/names]
                 (kill/stop! control test node))))))
       (finally (run! io/delete-file (reverse (file-seq ^File dir))))))))

(defn- normal! [test node id committed]
  (spit (store/path! test node "attempts" (str id) "server.log")
        (str "kv " (subs node 1) ": normal, view 1, primary 2, committed " committed "\n")
        :append true))

(defn- fixture! [test text]
  (spit (store/path! test "n1" "fixture") text))

(deftest gate-uses-the-current-attempt-and-preserves-both-treatments
  (with-group
    (fn [test control]
      (is (= {:result :noop, :reason :none-down} (kill/restart-one! control test)))
      (let [killed (kill/kill-one! control test)]
        (is (= {:result :killed, :node "n1", :id 0, :role :primary}
               (dissoc killed :at)))
        (is (= :down (db/pause! (:db test) test "n1")))
        (is (= :down (db/resume! (:db test) test "n1")))
        (is (= {:result :started, :node "n1", :id 1, :kind :kept}
               (kill/restart-one! control test)))
        (let [[old current] (servers/starts test "n1")]
          (is (= {:id 0, :kind :new, :status 137, :end :kill, :aside []}
                 (select-keys old [:id :kind :status :end :aside])))
          (is (<= 1000000000 (- (:started current) (:at killed))))
          (is (every? #(re-find #"replicated argv" (slurp (:log %))) [old current]))
          (is (re-find #"kept original log" (slurp (:log current))))
          (is (nil? (:normal current)))
          (is (not= (:log old) (:log current)))
          (let [pid (parse-long (str/trim (slurp (io/file (.getParentFile ^File (:log old)) "server.pid"))))]
            (is (.isEmpty (java.lang.ProcessHandle/of pid)))))
        (let [before (util/relative-time-nanos)]
          (is (= {:result :refused, :node "n2", :reason :peers-ineligible, :peers ["n1"]}
                 (kill/kill-one! control test)))
          (is (< (- (util/relative-time-nanos) before) 1000000000)))
        ; n1's old NORMAL does not qualify n2's kill, but n1 can be killed again.
        (is (= {:result :killed, :node "n1", :id 1, :role :unknown}
               (dissoc (kill/kill-one! control test) :at)))
        (let [aside "log.0123456789abcdef"
              aside-file (store/path! test "n1" "data" aside)]
          (spit aside-file "not the live log")
          (is (= {:result :all-started, :starts [{:node "n1", :id 2, :kind :empty}]}
                 (kill/final-start! control test)))
          (is (false? (.exists aside-file)))
          (is (= [aside] (:aside (nth (servers/starts test "n1") 1)))))
        (is (not (re-find #"kept original log" (slurp (:log (last (servers/starts test "n1")))))))
        (dotimes [_ 2]
          (is (= {:result :refused, :node "n2", :reason :peers-ineligible, :peers ["n1"]}
                 (kill/kill-one! control test))))
        (normal! test "n1" 2 17)
        (kill/observe! control test)
        (let [observed (:normal (last (servers/starts test "n1")))]
          (is (= 17 (:committed observed)))
          (is (<= (:started (last (servers/starts test "n1")))
                  (:time observed) (util/relative-time-nanos)))
          (normal! test "n1" 2 23)
          (kill/observe! control test)
          (is (= observed (:normal (last (servers/starts test "n1"))))))
        (is (= "n2" (:node (kill/kill-one! control test))))
        (is (= :kill (:end (first (servers/starts test "n2")))))
        (kill/stop! control test "n1")
        (is (= {:status 0, :end :term, :aside []}
               (select-keys (last (servers/starts (dissoc test :db) "n1")) [:status :end :aside])))))))

(deftest retries-only-the-specific-startup-refusal
  (doseq [[mode want-ends] [["retry" [:kill :memlock-retry nil]]
                           ["retry-forever" [:kill :memlock-retry :memlock-retry :memlock-retry :unexpected]]
                           ["broken" [:kill :unexpected]]
                           ["sanitizer" [:kill :unexpected]]]]
    (testing mode
      (with-group
        (fn [test control]
          (fixture! test mode)
          (kill/kill-one! control test)
          (if (= "retry" mode)
            (is (= {:result :started, :node "n1", :id 2, :kind :kept}
                   (kill/restart-one! control test)))
            (is (thrown-with-msg? clojure.lang.ExceptionInfo #"start"
                                  (kill/restart-one! control test))))
          (let [attempts (servers/starts test "n1")]
            (is (= want-ends (mapv :end attempts)))
            (is (every? #(= :kept (:kind %)) (rest attempts)))
            (doseq [retry (filter #(= :memlock-retry (:end %)) attempts)]
              (is (= 1 (:status retry)))
              (is (re-find #"no more memory can be locked. RLIMIT_MEMLOCK" (slurp (:log retry))))
              (is (nil? (:normal retry))))))))))

(deftest an-uncommanded-137-is-not-a-deliberately-down-node
  (with-group
    (fn [test control]
      (spit (store/path! test "n1" "exit-now") "")
      (let [deadline (+ (System/nanoTime) 3000000000)]
        (loop []
          (when (and (nil? (kill/startup-exit control "n1")) (< (System/nanoTime) deadline))
            (Thread/sleep 10)
            (recur))))
      (let [signals (atom [])]
        (with-redefs [c/exec (fn [& args] (swap! signals conj args))]
          (doseq [f [db/pause! db/resume!]]
            (is (thrown-with-msg? clojure.lang.ExceptionInfo #"wasn't killed"
                                  (f (:db test) test "n1"))))
          (is (thrown-with-msg? clojure.lang.ExceptionInfo #"wasn't killed"
                                (kill/final-start! control test)))
          (is (empty? @signals))))
      (kill/stop! control test "n1")
      (is (= {:status 137, :end :unexpected, :aside []}
             (select-keys (first (servers/starts test "n1")) [:status :end :aside]))))))

(defn- crash! [control test f]
  (:value (nemesis/invoke! (kill/->CrashFault control nil (:durability test :replicated)) test {:type :info, :f f})))

(defn- await-normal [test node]
  (let [deadline (+ (System/nanoTime) 2000000000)]
    (loop []
      (or (:normal (last (servers/starts test node)))
          (when (< (System/nanoTime) deadline)
            (Thread/sleep 20)
            (recur))))))

(deftest durable-group-exits-before-starting-and-returns-on-kept-disks
  (with-group :durable
    (fn [test]
      (doseq [node nodes/names]
        (spit (store/path! test node "auto-normal") "")))
    (fn [test control]
      (let [fault (nemesis/setup! (kill/->CrashFault control nil (:durability test :replicated)) test)
            order (vec (reverse nodes/names))]
        (try
          (with-redefs [random/shuffle #(vec (reverse %))]
            (let [before (util/relative-time-nanos)
                  {:keys [result kills]} (crash! control test :kill-group)
                  after (util/relative-time-nanos)]
              (is (= :killed-group result))
              (is (= (set nodes/names) (set (map :node kills))))
              (doseq [{:keys [node id at role]} kills]
                (let [[found :as starts] (servers/starts test node)]
                  (is (= 1 (count starts)))
                  (is (= [0 :kill 137 at []] [id (:end found) (:status found) (:at found) (:aside found)]))
                  (is (#{:primary :backup :unknown} role))
                  (is (<= before at after))
                  (let [observed (get-in found [:normal :time])]
                    (is (and (integer? observed) (<= 0 observed at))))
                  (is (= 7 (get-in found [:normal :committed])))
                  (is (= :down (db/resume! (:db test) test node)))))
              ; Leave the whole group down for several observer polls.
              (Thread/sleep 180)
              (is (= {:result :refused, :reason :not-enough-live}
                     (crash! control test :kill-group)))
              (let [first (kill/restart-one! control test)
                    {:keys [result starts]} (kill/final-start! control test)]
                (is (= :started (:result first)))
                (is (= :all-started result))
                (is (= order (mapv :node (cons first starts))))
                (is (= [:kept :kept :kept] (mapv :kind (cons first starts))))
                (is (= {:result :all-started, :starts []} (kill/final-start! control test)))
                (doseq [node nodes/names]
                  (let [[found kept] (servers/starts test node)]
                    (is (<= 1000000000 (- (:started kept) (:at found))))
                    (is (every? #(re-find #"durable argv" (slurp (:log %))) [found kept]))
                    (is (re-find #"kept original log" (slurp (:log kept)))))
                  (spit (store/path! test node "report-normal") ""))
                (let [times (map #(:started (last (servers/starts test %))) order)]
                  (is (every? #(<= 200000000 %) (map - (rest times) times))))
                ; No restart/kill invocation is available to scan these lines.
                (doseq [node nodes/names]
                  (is (= 7 (:committed (await-normal test node)))))))
            (is (= :killed (:result (kill/kill-one! control test))))
            (let [{:keys [node kind]} (kill/restart-one! control test)]
              (is (= :kept kind) "whole returns did not spend the ordinary kept turn")
              (is (= 7 (:committed (await-normal test node)))))
            (let [{:keys [result kills]} (crash! control test :kill-group)
                  {:keys [node kind]} (kill/restart-one! control test)]
              (is (= :killed-group result))
              (is (= 2 (count (set (map :node kills)))))
              (is (= :kept kind) "a down peer cannot qualify an owed empty decision")
              (is (= 7 (:committed (await-normal test node))))
              (let [{:keys [starts]} (kill/final-start! control test)]
                (is (= (disj (set (map :node kills)) node) (set (map :node starts))))
                (is (= [:empty] (mapv :kind starts)) "fallback did not spend the empty turn"))))
          (finally (nemesis/teardown! fault test)))))))

(deftest durable-empty-needs-both-current-live-normal-observations
  (with-group :durable
    #(spit (store/path! % "n2" "no-founding-normal") "")
    (fn [test control]
      (swap! control assoc :next-kind :empty)
      (fixture! test "retry-empty")
      (is (= "n1" (:node (kill/kill-one! control test))))
      (is (= {:result :started, :node "n1", :id 1, :kind :kept} (kill/restart-one! control test)))
      (is (nil? (:normal (first (servers/starts test "n2")))))
      (normal! test "n2" 0 11)
      (swap! control assoc :turn 0)
      (let [killed (kill/kill-one! control test)
            wipe @#'kill/wipe!
            at-wipe (promise)]
        (is (= :killed (:result killed)) "a kept start need not be NORMAL before it is killed")
        (with-redefs-fn {#'kill/wipe! (fn [test node]
                                      (deliver at-wipe (util/relative-time-nanos))
                                      (wipe test node))}
          #(is (= {:result :started, :node "n1", :id 3, :kind :empty} (kill/restart-one! control test))))
        (let [[_ _ retry empty] (servers/starts test "n1")]
          (is (= [:empty 1 :memlock-retry] ((juxt :kind :status :end) retry)))
          (is (and (realized? at-wipe)
                   (<= (:at killed) (:emptied-at retry) @at-wipe (:started retry))))
          (is (nil? (:emptied-at empty)))
          (is (nil? (:normal empty)))
          (is (not (re-find #"kept original log" (slurp (:log empty)))))))
      (let [n2-log (store/path! test "n2" "data" "log")]
        (is (= "n2" (:node (kill/kill-one! control test))))
        (is (= :kept (:kind (kill/restart-one! control test))))
        (swap! control assoc :turn 1)
        (is (= "n2" (:node (kill/kill-one! control test))))
        (is (= {:result :all-started, :starts [{:node "n2", :id 2, :kind :kept}]}
               (kill/final-start! control test)) "final repair cannot wait for the indebted peer")
        (is (.exists n2-log) "n1's old NORMAL does not authorize losing n2's disk")
        (is (nil? (:emptied-at (last (servers/starts test "n2")))))))))

(deftest incomplete-group-cannot-be-repaired-as-a-success
  (with-group :durable identity
    (fn [test control]
      (let [send @#'kill/deliver-signal!
            collect @#'kill/collect!
            calls (atom [])]
        (with-redefs-fn {#'kill/deliver-signal! (fn [signal attempt]
                                                (when-not (= 2 (count (swap! calls conj signal)))
                                                  (send signal attempt)))
                          #'kill/collect! (fn [test node attempt]
                                            (is (= [:kill :kill :kill] @calls)
                                                "no exit wait before all group signals")
                                            (collect test node attempt))}
          #(is (thrown-with-msg? clojure.lang.ExceptionInfo #"SIGKILL"
                                 (crash! control test :kill-group))))
        (is (= [:kill :kill :kill] @calls))
        (is (= 2 (count (filter #{137} (map #(-> (servers/starts test %) first :status) nodes/names)))))
        (is (thrown-with-msg? clojure.lang.ExceptionInfo #"incomplete"
                              (kill/final-start! control test)))
        (is (every? #(= 1 (count (servers/starts test %))) nodes/names))))))
