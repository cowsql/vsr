(ns vsr.kv.checker-test
  "Written histories pin each part of the composed checker independently of
  the live group. A run with in-process clients and stand-in node controls
  exercises the actual Jepsen generators, nemeses and history recorder."
  (:require [clojure.java.io :as io]
            [clojure.test :refer [deftest is testing]]
            [clojure.tools.cli :as options]
            [jepsen [checker :as checker]
                    [cli :as cli]
                    [client :as jclient]
                    [control :as control]
                    [core :as jepsen]
                    [generator :as gen]
                    [history :as h]
                    [random :as random]
                    [store :as store]
                    [util :as util]]
            [jepsen.history.task :as task]
            [jepsen.net.proto :as net]
            [vsr.kv :as kv]
            [vsr.kv [client :as client]
                    [db :as db]
                    [kill :as kill]
                    [kill-test :as crash]
                    [nodes :as nodes]])
  (:import (java.io File)
           (java.nio.file Files)
           (java.nio.file.attribute FileAttribute)))

(def good-history
  "Each transaction with the line that answers it. One ends before the next
  begins, and each process has its own."
  [[0 [[:r 1 nil]]                  "ok get 1"] ; Of an absent key: empty.
   [0 [[:append 1 1]]               "ok append 1 1"]
   [2 [[:r 1 nil]]                  "ok get 1 1"]
   [1 [[:append 1 2] [:append 2 1]] "ok append 1 2; append 2 1"]
   [2 [[:r 1 nil] [:r 2 nil]]       "ok get 1 1 2; get 2 1"]
   [1 [[:append 1 3] [:r 1 nil]]    "ok append 1 3; get 1 1 2 3"]
   [0 [[:r 1 nil]]                  "ok get 1 1 2 3"]])

(defn- answer
  "The good history with another answer to the transaction at an index."
  [index line]
  (assoc-in good-history [index 2] line))

(defn- history [answers]
  (h/history
    (for [[process transaction line] answers
          :let [invocation {:type :invoke, :process process, :f :txn
                            :value transaction}]
          op [invocation (client/complete invocation line)]]
      op)))

(def good-servers
  "The files of a run, as vsr.kv.db and vsr.kv.client leave them."
  (into {"clients/1.log" ""}
        (for [node ["n1" "n2" "n3"]
              [file text] {"server.pid"  "7\n"
                           "server.log"  "kv 1: started\n"
                           "server.exit" "0\n"}]
          [(str node "/" file) text])))

(defn- with-store [f]
  (let [directory (.toFile (Files/createTempDirectory
                             "vsr-kv" (make-array FileAttribute 0)))]
    (try
      (with-redefs [store/base-dir (.getPath directory)]
        (f))
      (finally
        (run! io/delete-file (reverse (file-seq ^File directory)))))))

(defn- write-files! [test files]
  (doseq [[file text] files]
    (spit (store/path! test file) text)))

(defn- check-run [test history]
  (let [results (checker/check-safe (:checker test) test history)
        executor (h/executor history)
        deadline (+ (System/nanoTime) 10000000000)]
    ;; Elle can return its verdict before its incompatible-order renderer
    ;; finishes. Its filtered histories share this executor. Drain it before
    ;; with-store walks and deletes the temporary tree.
    (loop []
      (cond
        (task/state-done? (task/executor-state executor)) results
        (<= deadline (System/nanoTime))
        (throw (ex-info "Checker fixture still has outstanding history tasks"
                        {:store store/base-dir}))
        :else (do (Thread/sleep 10) (recur))))))

(deftest checker-diagnostics-finish-before-store-cleanup
  (with-store
    (fn []
      (let [report (io/file store/base-dir "diagnostic.txt")
            submitted (promise)
            render (promise)
            test {:checker (reify checker/Checker
                             (check [_ _ history _]
                               (deliver submitted
                                        (h/task history write-diagnostic []
                                          @render
                                          (spit report "diagnostic\n")))
                               {:valid? false}))}
            results (future (check-run test (history good-history)))
            writer (deref submitted 5000 nil)]
        (try
          (is (some? writer))
          (is (= ::pending (deref results 100 ::pending))
              "the verdict must not release the fixture while its writer is blocked")
          (finally (deliver render true)))
        (is (= {:valid? false} (deref results 5000 ::pending)))
        (when writer @writer)
        (is (= "diagnostic\n" (slurp report)))))))

(defn- check-history
  "The results of a run's own checker."
  [options history files]
  (with-store
    (fn []
      (let [options (merge {:kv "kv", :rate 1, :time-limit 1, :nemesis-interval 10
                            :recovery 10, :min-ok (count good-history)}
                           options)
            test    (assoc (kv/kv-test options) :start-time "now")]
        (write-files! test files)
        (check-run test history)))))

(defn- check [answers files]
  (check-history {} (history answers) files))

(defn- refused-by
  "The parts of the check that don't find the run valid."
  [results]
  (set (for [part [:elle :outcomes :servers :recovery]
             :when (and (contains? results part)
                        (not (true? (:valid? (part results)))))]
         part)))

(deftest a-run-without-a-defect-is-valid
  (let [results (check good-history good-servers)]
    (is (true? (:valid? results)))
    (is (= #{} (refused-by results)))
    (is (not (contains? results :recovery)))
    (is (= {:ok 7, :fail 0, :info 0}
           (select-keys (:outcomes results) [:ok :fail :info])))))

(deftest elle-refuses
  (doseq [[defect answers anomaly]
          [["a lost append: 2 was read, and then it wasn't there"
            (answer 6 "ok get 1 1 3")
            :incompatible-order]
           ["a doubled append"
            (answer 6 "ok get 1 1 2 3 3")
            :duplicate-elements]
           ["a stale read: empty, after the append had been answered"
            (answer 2 "ok get 1")
            :G-single-item-realtime]]]
    (testing defect
      (let [results (check answers good-servers)]
        (is (false? (:valid? results)))
        (is (= #{:elle} (refused-by results)))
        (is (false? (:valid? (:elle results))))
        (is (contains? (set (:anomaly-types (:elle results))) anomaly))))))

(deftest outcomes-refuse
  (doseq [[defect answers counts]
          [["a :fail"
            (conj good-history [0 [[:append 3 1]] "fail limit"])
            {:ok 7, :fail 1, :info 0}]
           ["an :info"
            (conj good-history [0 [[:append 3 1]] "info timeout"])
            {:ok 7, :fail 0, :info 1}]
           ["too few :ok"
            (pop good-history)
            {:ok 6, :fail 0, :info 0}]]]
    (testing defect
      (let [results (check answers good-servers)]
        (is (false? (:valid? results)))
        (is (= #{:outcomes} (refused-by results)))
        (is (= counts (select-keys (:outcomes results)
                                   [:ok :fail :info])))))))

(deftest servers-refuse
  (doseq [[defect files]
          [["a server that was dead before its SIGTERM"
            (assoc good-servers "n2/server.early" "")]
           ["a server whose end nobody saw"
            (dissoc good-servers "n2/server.exit")]
           ["a status other than 0"
            (assoc good-servers "n2/server.exit" "1\n")]
           ["a sanitizer's report of a server"
            (assoc good-servers "n2/server.log"
                   "kv 2: started\n==7==ERROR: AddressSanitizer: SEGV\n")]
           ["a sanitizer's report of a client"
            (assoc good-servers "clients/1.log"
                   "kv.c:1:2: runtime error: signed integer overflow\n")]]]
    (testing defect
      (let [results (check good-history files)]
        (is (false? (:valid? results)))
        (is (= #{:servers} (refused-by results)))))))

(defn- nemesis [time f value]
  {:time time, :process :nemesis, :type :info, :f f, :value value})

(defn- txn [time type process value]
  {:time time, :type type, :process process, :f :txn, :value value})

(defn- timed-history
  "Written in seconds to show the settle boundary. Jepsen records nanoseconds."
  [suffix]
  (h/history
    (->> (concat (map-indexed (fn [time op] (assoc (dissoc (into {} op) :index) :time time))
                              (history good-history))
                 suffix)
         (map #(update % :time * 1000000000)))))

(def ^:private resumed {"n1" :resumed, "n2" :resumed, "n3" :resumed})
(def ^:private read-one [[:r 1 nil]])
(def ^:private read-result [[:r 1 [1 2 3]]])

(def ^:private faults-history
  [; Ordinary repairs cannot mark the beginning of recovery.
   (nemesis 14 :resume :all)
   (nemesis 15 :resume resumed)
   (txn 15 :invoke 4 read-one)
   (txn 16 :fail 4 read-one)
   (nemesis 16 :final-stop-partition nil)
   (nemesis 18 :final-stop-partition :network-healed)
   (nemesis 19 :final-resume :all)
   (nemesis 21 :final-resume resumed)
   ; A late :info for this invocation does not fail recovery.
   (txn 22 :invoke 3 [[:append 8 1]])
   (txn 23 :invoke 0 read-one)
   (txn 24 :ok 0 read-result)
   (txn 25 :info 3 [[:append 8 1]])
   (txn 26 :invoke 1 read-one)
   (txn 27 :ok 1 read-result)])

(defn- check-faults [suffix]
  (check-history {:faults #{:partition :pause}, :settle 2, :recovery 5
                  :min-recovery-ok 2}
                 (timed-history suffix) good-servers))

(deftest a-run-that-recovers-is-valid
  (let [results (check-faults faults-history)]
    (is (true? (:valid? results)))
    (is (= #{} (refused-by results)))
    (is (= {:ok 9, :fail 1, :info 1}
           (select-keys (:outcomes results) [:ok :fail :info])))
    (is (= {:valid? true, :cutoff 23000000000, :ok 2}
           (select-keys (:recovery results) [:valid? :cutoff :ok])))))

(deftest recovery-refuses
  (let [quiet (filterv #(not= 3 (:process %)) faults-history)]
    (doseq [[defect suffix evidence]
            [["an :info invoked at the inclusive cutoff, despite enough later successes"
              (-> faults-history
                  (assoc-in [8 :time] 23)
                  (conj (txn 28 :invoke 2 read-one) (txn 29 :ok 2 read-result)))
              {:ok 3, :info 1}]
             ["too few recovery successes, despite enough overall"
              (subvec faults-history 0 12)
              {:ok 1}]
             ["an invocation with no completion, despite enough successes"
              (conj faults-history (txn 28 :invoke 0 read-one))
              {:incomplete 1}]
             ["a final resume invocation with no completion, despite a successful suffix"
              (into (subvec quiet 0 7) (subvec quiet 8))
              {:missing-cleanup #{:final-resume}}]
             ["a final resume returning :info with an error, despite a successful suffix"
              (assoc quiet 7 (assoc (nemesis 21 :final-resume :all)
                                    :error "indeterminate: CONT failed"))
              {:missing-cleanup #{:final-resume}}]]]
      (testing defect
        (let [results (check-faults suffix)]
          (is (false? (:valid? results)))
          (is (= #{:recovery} (refused-by results)))
          (is (= evidence (select-keys (:recovery results) (keys evidence)))))))))

(defn- list-client
  "An atomic list store shared by all workers, with no transport or faults."
  []
  (let [lists (atom {})]
    (reify jclient/Client
      (open! [this _ _] this)
      (setup! [this _] this)
      (invoke! [_ _ op]
        (locking lists
          (assoc op :type :ok
                 :value (mapv (fn [[f k v :as mop]]
                                (case f
                                  :r      [:r k (get @lists k)]
                                  :append (do (swap! lists update k (fnil conj []) v)
                                              mop)))
                              (:value op)))))
      (teardown! [_ _])
      (close! [_ _]))))

(defn- exercise [faults]
  (with-store
    (fn []
      (let [signals (atom [])
            network (atom [])]
        (with-redefs [nodes/net (reify net/Net
                                  (heal! [_ _] (swap! network conj :heal))
                                  net/PartitionAll
                                  (drop-all! [_ _ grudge] (swap! network conj grudge)))
                      control/exec (fn [& args] (swap! signals conj args))
                      client/client list-client
                      store/update-current-symlink! (fn [_])
                      util/log-op (fn [_])]
          (let [test (-> (kv/kv-test {:kv "kv", :faults faults, :time-limit 1
                                     :nemesis-interval 0.1, :rate 120
                                     :settle 0.2, :recovery 0.6
                                     :min-ok 1, :min-recovery-ok 1})
                         jepsen/prepare-test)
                test (assoc test :sessions (zipmap (:nodes test) (repeat (:remote test))))]
            (write-files! test (select-keys good-servers (map #(str % "/server.pid")
                                                           (:nodes test))))
            (store/with-handle [test test]
              (let [test (store/save-0! test)
                    run (random/with-seed 493
                          (util/with-relative-time
                            (jepsen/run-case! test)))]
                (write-files! run good-servers)
                {:history (vec (:history run))
                 :signals @signals
                 :network @network
                 :results (check-run run (:history run))}))))))))

(deftest actual-package-operations-prove-recovery
  (doseq [[faults expected]
          [[#{} {}]
           [#{:partition} {:final-stop-partition :network-healed}]
           [#{:pause} {:final-resume resumed}]
           [#{:partition :pause} {:final-stop-partition :network-healed
                                  :final-resume resumed}]]]
    (testing (pr-str faults)
      (let [{:keys [history signals network results]} (exercise faults)
            finals (filter (comp #{:final-stop-partition :final-resume} :f) history)
            completions (map second (partition 2 finals))
            invocations (filter h/invoke? history)
            appends (mapcat #(filter (comp #{:append} first) (:value %)) invocations)
            cutoff (when-let [completion (last completions)]
                     (+ 200000000 (:time completion)))]
        (is (true? (:valid? results)) (pr-str results))
        (is (= (* 2 (count expected)) (count finals)))
        (is (every? #(= [:nemesis :info] ((juxt :process :type) %)) finals))
        (is (= expected (into {} (map (juxt :f :value)) completions)))
        (is (= (boolean (seq faults)) (contains? results :recovery)))
        (is (= cutoff (get-in results [:recovery :cutoff])))
        (when cutoff
          (is (some #(< (:time %) (:time (first finals))) invocations))
          (is (not-any? #(< (:index (first finals)) (:index %) (:index (last finals)))
                        invocations))
          (is (some #(<= (:time (last completions)) (:time %) (dec cutoff)) invocations))
          (is (some #(<= cutoff (:time %)) invocations)))
        (is (= (count appends) (count (set appends))))
        (if (contains? faults :partition)
          (is (some map? network))
          (is (empty? network)))
        (if (contains? faults :pause)
          (is (some #{[:kill "-STOP" 7]} signals))
          (is (empty? signals)))))))

(defn- parse-cli [& args]
  (with-redefs [cli/run! (fn [commands [command & arguments]]
                          (options/parse-opts arguments (get-in commands [command :opt-spec])))]
    (apply kv/-main "test" "--kv" "/bin/true" args)))

(deftest cli-only-accepts-supported-faults
  (let [{:keys [options errors]} (parse-cli "--nemesis" "partition,pause")]
    (is (empty? errors))
    (is (= {:faults #{:partition :pause}, :nemesis-interval 10
            :settle 15, :recovery 10, :min-recovery-ok 500}
           (select-keys options [:faults :nemesis-interval :settle
                                 :recovery :min-recovery-ok]))))
  (is (empty? (:faults (:options (parse-cli)))))
  (doseq [fault [:partition :pause :kill]]
    (let [{:keys [options errors]} (parse-cli "--nemesis" (name fault))]
      (is (empty? errors))
      (is (= #{fault} (:faults options)))))
  (is (= #{:partition :pause :kill}
         (get-in (parse-cli "--nemesis" "pause,kill,partition") [:options :faults])))
  (doseq [faults ["reboot" "pause,packet" "partition," ""]]
    (is (seq (:errors (parse-cli "--nemesis" faults))) faults)))

(deftest final-recovery-needs-completed-start-and-only-accepts-a-repaired-down-node
  (let [faults #{:partition :pause :kill}
        resume-down (assoc resumed "n1" :down)
        start {:result :all-started, :starts [{:node "n1", :id 1, :kind :kept}]}
        repairs [(nemesis 16 :final-stop-partition nil)
                 (nemesis 18 :final-stop-partition :network-healed)
                 (nemesis 19 :final-resume :all)
                 (nemesis 21 :final-resume resume-down)
                 (nemesis 22 :final-start nil)
                 (nemesis 23 :final-start start)]
        clients [(txn 23 :invoke 0 read-one) (txn 24 :fail 0 read-one)
                 (txn 25 :invoke 1 read-one) (txn 26 :ok 1 read-result)]
        recovery (fn [faults repairs]
                   (-> (check-history {:faults faults, :settle 2, :min-recovery-ok 1}
                                      (timed-history (concat repairs clients)) good-servers)
                       :recovery))]
    (is (= {:valid? true, :cutoff 25000000000, :ok 1}
           (select-keys (recovery faults repairs) [:valid? :cutoff :ok])))
    (doseq [[broken missing]
            [[(pop repairs) :final-start]
             [(assoc-in repairs [5 :f] :restart-one) :final-start]
             [(assoc-in repairs [5 :error] "failed to start") :final-start]
             [(assoc-in repairs [5 :value :starts] []) :final-resume]
             [(assoc-in repairs [5 :value :starts 0 :node] "n2") :final-resume]
             [(assoc-in repairs [5 :value :starts 0 :id] nil) :final-start]]]
      (let [result (recovery faults broken)]
        (is (false? (:valid? result)))
        (is (contains? (:missing-cleanup result) missing))))
    (is (= #{:final-resume}
           (:missing-cleanup (recovery #{:partition :pause} (subvec repairs 0 4)))))))

(deftest actual-package-heals-resumes-and-starts-before-load
  (with-store
    (fn []
      (let [binary (io/file store/base-dir "kv-fixture")
            signals (atom [])
            network (atom [])]
        (spit binary crash/script)
        (.setExecutable binary true)
        (with-redefs [nodes/enter (constantly [])
                      nodes/net (reify net/Net
                                  (heal! [_ _] (swap! network conj :heal))
                                  net/PartitionAll
                                  (drop-all! [_ _ grudge] (swap! network conj grudge)))
                      control/exec (fn [& args] (swap! signals conj args))
                      client/client list-client
                      store/update-current-symlink! (fn [_])
                      util/log-op (fn [_])]
          (let [test (-> (kv/kv-test {:kv (.getPath binary), :faults #{:partition :pause :kill}
                                     :time-limit 0.6, :nemesis-interval 10, :rate 50
                                     :settle 0, :recovery 0.7, :min-ok 1, :min-recovery-ok 1})
                         (update :generator
                                 #(gen/on-update
                                    (fn [g test ctx op]
                                      ; The stand-in process reports NORMAL only
                                      ; after Jepsen records final-start done.
                                      (when (and (= :final-start (:f op))
                                                 (= :all-started (get-in op [:value :result])))
                                        (spit (store/path! test "n1" "report-normal") ""))
                                      ; on-update handles updates instead of
                                      ; forwarding them to the load generator.
                                      (update g :gen gen/update test ctx op))
                                    %))
                         jepsen/prepare-test)
                test (assoc test :sessions (zipmap (:nodes test) (repeat (:remote test))))
                control (:crashes (:db test))]
            (try
              (doseq [node nodes/names]
                (spit (store/path! test node "auto-normal") "")
                (kill/found! control test node))
              (store/with-handle [test test]
                (let [test (store/save-0! test)
                      run (random/with-seed 493
                            (util/with-relative-time (jepsen/run-case! test)))
                      ops (:history run)
                      finals (filter (comp #{:final-stop-partition :final-resume :final-start} :f) ops)
                      [kill-invoke killed] (filter #(= :kill-one (:f %)) ops)
                      [heal resume start :as done] (map second (partition 2 finals))
                      revived (last (db/starts test "n1"))]
                  (is (nil? (:value kill-invoke)))
                  (is (= :killed (get-in killed [:value :result])))
                  (is (<= (:time kill-invoke) (get-in killed [:value :at]) (:time killed)))
                  (is (empty? (filter #(= :restart-one (:f %)) ops)))
                  (is (= [:final-stop-partition :final-resume :final-start] (mapv :f done)))
                  (is (= :network-healed (:value heal)))
                  (is (= (assoc resumed "n1" :down) (:value resume)))
                  (is (= {:result :all-started, :starts [{:node "n1", :id 1, :kind :kept}]}
                         (:value start)))
                  (is (<= (:time (nth finals 4)) (:started revived) (:time start)))
                  (is (< (:time start) (get-in revived [:normal :time]) (:time (last (h/client-ops ops)))))
                  (is (= 7 (get-in revived [:normal :committed])))
                  (is (not-any? #(< (:index (first finals)) (:index %) (:index start)) (h/client-ops ops)))
                  (is (= :heal (last @network)))
                  (is (some #(= [:kill "-CONT"] (take 2 %)) @signals))
                  (let [results (check-run run ops)]
                    (is (true? (get-in results [:elle :valid?])))
                    (is (true? (get-in results [:recovery :valid?]))))))
              (finally
                (doseq [node nodes/names] (kill/stop! control test node))))))))))
