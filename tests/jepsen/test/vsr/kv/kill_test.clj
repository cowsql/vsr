(ns vsr.kv.kill-test
  "Exercise crash controls with ordinary local processes and per-start logs.
   The script never uses a network, io_uring, or the library's store."
  (:require [clojure.java.io :as io]
            [clojure.string :as str]
            [clojure.test :refer [deftest is testing]]
            [jepsen [control :as c] [db :as db] [store :as store] [util :as util]]
            [vsr.kv [db :as servers] [kill :as kill] [nodes :as nodes]])
  (:import (java.io File)
           (java.nio.file Files)
           (java.nio.file.attribute FileAttribute)))

(def script "#!/bin/sh
set -eu
kind=$1 n=$2 data=$3
if [ \"$kind\" = recover ] && [ \"$n\" = 1 ]; then
    case $(cat \"$data/../fixture\" 2>/dev/null || :) in
        retry)
            if [ \"${PWD##*/}\" = 1 ]; then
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
    printf 'kv %s: started over %s, with 1 KiB of locked memory\nkv %s: normal, view 0, primary 1, committed 7\n' \"$n\" \"$data\" \"$n\" >&2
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

(defn with-group [f]
  (let [dir (.toFile (Files/createTempDirectory "vsr-kill" (make-array FileAttribute 0)))
        binary (io/file dir "kv-fixture")]
    (try
      (spit binary script)
      (.setExecutable binary true)
      (with-redefs [store/base-dir (.getPath dir), nodes/enter (constantly [])]
        (let [test {:name "crash-test", :start-time "now", :nodes nodes/names,
                    :kv (.getPath binary), :faults #{:kill}}
              db (servers/servers)]
          (util/with-relative-time
            (try
              (doseq [node nodes/names] (kill/found! (:crashes db) test node))
              (f (assoc test :db db) (:crashes db))
              (finally
                (doseq [node nodes/names]
                  (kill/stop! (:crashes db) test node)))))))
      (finally (run! io/delete-file (reverse (file-seq ^File dir)))))))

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
