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
                    [db :as jdb]
                    [generator :as gen]
                    [history :as h]
                    [nemesis :as jnemesis]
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

(defn- checker-test-map [options start-time]
  (-> (merge {:kv "kv", :rate 1, :time-limit 1, :nemesis-interval 10
              :recovery 10, :min-ok (count good-history)} options)
      kv/kv-test
      (assoc :start-time start-time)))

(defn- check-history
  "The results of a run's own checker."
  [options history files]
  (with-store
    (fn []
      (let [test (checker-test-map options "now")]
        (write-files! test files)
        (check-run test history)))))

(defn- check [answers files]
  (check-history {} (history answers) files))

(defn- refused-by
  "The parts of the check that don't find the run valid."
  [results]
  (set (for [part [:elle :outcomes :servers :recovery :rejoined :kills]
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

(defn- ns-at [seconds] (* seconds 1000000000))

(defn- observed [seconds committed]
  {:time (ns-at seconds), :committed committed})

(defn- killed [node id seconds role]
  {:result :killed, :node node, :id id, :at (ns-at seconds), :role role})

(defn- started [node id kind]
  {:result :started, :node node, :id id, :kind kind})

(defn- fault [begin end f value]
  [(nemesis begin f nil) (nemesis end f value)])

(def ^:private kill-answers
  (into {}
        (map (fn [value] [((juxt :node :id) value) value]))
        [(killed "n1" 0 15 :primary) (killed "n1" 2 21 :unknown)
         (killed "n2" 0 26 :backup) (killed "n3" 0 31 :backup)]))

(defn- launch-diagnostic [node]
  (str "kv " (nodes/replica-id node) ": failed: the engine's payload pool: no more memory can be locked. "
       "RLIMIT_MEMLOCK (ulimit -l) is 8192 KiB, for all processes of this user together"))

(def ^:private kill-ledgers
  {"n1" [{:kind :new, :end :kill, :status 137, :at (ns-at 15)}
         {:kind :kept, :end :memlock-retry, :status 1, :started (ns-at 17)
          :launched? false, :diagnostic (launch-diagnostic "n1"), :text (launch-diagnostic "n1")}
         {:kind :kept, :end :kill, :status 137, :started (ns-at 18), :at (ns-at 21)}
         {:kind :empty, :end :term, :status 0, :started (ns-at 23), :normal (observed 24 61)}]
   "n2" [{:kind :new, :end :kill, :status 137, :at (ns-at 26)}
         {:kind :kept, :end :term, :status 0, :started (ns-at 28), :normal (observed 29 78)}]
   "n3" [{:kind :new, :end :kill, :status 137, :at (ns-at 31)}
         {:kind :empty, :end :term, :status 0, :started (ns-at 34), :normal (observed 35 89)}]})

(def ^:private kill-ops
  (vec (concat
         (fault 13 14 :restart-one {:result :noop, :reason :none-down})
         (fault 14 16 :kill-one (kill-answers ["n1" 0]))
         (fault 16 19 :restart-one (started "n1" 2 :kept))
         (fault 19 20 :kill-one {:result :refused, :node "n2", :reason :peers-ineligible})
         (fault 20 22 :kill-one (kill-answers ["n1" 2]))
         (fault 22 24 :restart-one (started "n1" 3 :empty))
         (fault 25 27 :kill-one (kill-answers ["n2" 0]))
         (fault 27 29 :restart-one (started "n2" 1 :kept))
         (fault 30 32 :kill-one (kill-answers ["n3" 0])))))

(def ^:private final-return
  {:result :all-started, :starts [{:node "n3", :id 1, :kind :empty}]})

(defn- status-line [node state committed]
  (str "kv " (nodes/replica-id node) ": " state ", view 1, primary 2, committed " committed "\n"))

(defn- ledger-files [ledgers]
  (into {}
        (for [[node attempts] ledgers
              [id {:keys [status text kind normal] :as attempt}] (map-indexed vector attempts)
              :when attempt
              :let [text (or text (str (when (= :empty kind) (status-line node "recovering" 0))
                                       (when normal (status-line node "normal" (:committed normal)))))]
              [file contents] (cond-> {"attempt.edn" (pr-str (merge {:id id, :aside [], :launched? true}
                                                                    (dissoc attempt :status :text)))}
                                (not= ::missing text) (assoc "server.log" text)
                                (some? status) (assoc "server.exit" (str status "\n")))]
          [(str node "/attempts/" id "/" file) contents])))

(defn- check-kill-run
  ([faults ops final ledgers] (check-kill-run :replicated faults ops final ledgers))
  ([durability faults ops final ledgers]
   (let [repairs (when (faults :partition)
                   [(nemesis 32 :final-stop-partition nil)
                    (nemesis 33 :final-stop-partition :network-healed)])]
     (check-history {:durability durability, :faults faults, :settle 1, :min-recovery-ok 1}
                    (timed-history (concat ops repairs final
                                           [(txn 38 :invoke 0 read-one)
                                            (txn 39 :ok 0 read-result)]))
                    (ledger-files ledgers)))))

(def ^:private final-ops (fault 33 35 :final-start final-return))

(defn- check-kills [ledgers]
  (check-kill-run #{:kill} kill-ops final-ops ledgers))

(defn- killed-group [& kills]
  {:result :killed-group, :kills (mapv #(dissoc % :result) kills)})

(def ^:private whole
  (killed-group (killed "n1" 0 9 :primary) (killed "n2" 0 10 :backup) (killed "n3" 0 11 :backup)))

(def ^:private pair
  (killed-group (killed "n1" 2 22 :unknown) (killed "n2" 1 23 :backup)))

(def ^:private durable-ops
  (vec (concat
         (fault 8 11 :kill-group whole)
         (fault 11 13 :restart-one (started "n1" 1 :kept))
         (fault 13 15 :restart-one (started "n2" 1 :kept))
         (fault 15 17 :restart-one (started "n3" 1 :kept))
         (fault 18 20 :kill-one (killed "n1" 1 19 :primary))
         (fault 20 21 :restart-one (started "n1" 2 :kept))
         (fault 22 24 :kill-group pair)
         (fault 24 26 :restart-one (started "n1" 3 :kept)))))

(def ^:private durable-ledgers
  {"n1" [{:kind :new, :end :kill, :status 137, :at (ns-at 9), :text (status-line "n1" "normal" 7)}
         {:kind :kept, :end :kill, :status 137, :started (ns-at 12), :normal (observed 13 7), :at (ns-at 19)}
         {:kind :kept, :end :kill, :status 137, :started (ns-at 21), :at (ns-at 22)}
         ;; Still owes recovery; the empty turn cannot proceed with n2 down.
         {:kind :kept, :end :term, :status 0, :started (ns-at 25), :normal (observed 26 9)
          :text (str (status-line "n1" "recovering" 7) (status-line "n1" "normal" 9))}]
   "n2" [{:kind :new, :end :kill, :status 137, :at (ns-at 10), :normal (observed 8 7)}
         {:kind :kept, :end :kill, :status 137, :started (ns-at 14), :normal (observed 15 7), :at (ns-at 23)}
         {:kind :empty, :end :memlock-retry, :status 1, :started (ns-at 35), :emptied-at (ns-at 34)
          :launched? false, :diagnostic (launch-diagnostic "n2"), :text (launch-diagnostic "n2")}
         {:kind :empty, :end :term, :status 0, :started (ns-at 36), :normal (observed 37 10)}]
   "n3" [{:kind :new, :end :kill, :status 137, :at (ns-at 11), :normal (observed 8 7)}
         {:kind :kept, :end :term, :status 0, :started (ns-at 16), :normal (observed 17 7)}]})

(def ^:private durable-final
  (fault 33 37 :final-start {:result :all-started, :starts [{:node "n2", :id 3, :kind :empty}]}))

(deftest durable-paths-use-each-attempts-ordered-status-lines
  (let [run #(check-kill-run :durable #{:kill} durable-ops durable-final %)
        results (run durable-ledgers)]
    (is (true? (:valid? results)) (pr-str results))
    (is (= :durable (get-in results [:kills :durability])))
    (is (= [[["n1" 0] ["n2" 0] ["n3" 0]]] (get-in results [:kills :whole-groups])))
    (doseq [[node id text reason]
            [["n1" 1 (str (status-line "n1" "recovering" 7) (status-line "n1" "normal" 7))
              :kept-recovering-after-normal]
             ["n2" 3 (status-line "n2" "normal" 10) :empty-skipped-recovering]
             ["n2" 3 (str (status-line "n2" "normal" 10) (status-line "n2" "recovering" 0))
              :empty-skipped-recovering]
             ["n2" 3 (str (status-line "n1" "recovering" 0) (status-line "n2" "normal" 10))
              :empty-skipped-recovering]]]
      (testing (pr-str [node id text])
        (let [result (run (assoc-in durable-ledgers [node id :text] text))]
          (is (= #{:kills} (refused-by result)) (pr-str result))
          (is (= [{:node node, :id id, :reason reason}] (get-in result [:kills :return-errors]))))))
    (testing "an indebted predecessor is not assumed NORMAL, even when it founded the group"
      (let [ledgers (-> durable-ledgers
                        (assoc-in ["n1" 0 :text] "")
                        (assoc-in ["n1" 1 :text]
                                  (str (status-line "n1" "recovering" 7) (status-line "n1" "normal" 7))))]
        (is (true? (:valid? (run ledgers))))))))

(deftest replicated-empty-must-also-report-recovering
  (let [result (check-kills (assoc-in kill-ledgers ["n3" 1 :text] (status-line "n3" "normal" 89)))]
    (is (= #{:kills} (refused-by result)) (pr-str result))))

(deftest durable-wipes-use-the-first-attempt-and-current-peer-observations
  (doseq [[defect ledgers]
          [["a peer came up NORMAL after the wipe but before the successful retry"
            (assoc-in durable-ledgers ["n1" 3 :normal] (observed 36 9))]
           ["a peer's normal ledger entry needs its own status evidence"
            (assoc-in durable-ledgers ["n3" 1 :text] "")]
           ["the successful retry cannot move the wipe time"
            (-> durable-ledgers (update-in ["n2" 2] dissoc :emptied-at)
                (assoc-in ["n2" 3 :emptied-at] (ns-at 36)))]
           ["the wipe belongs inside the final-start operation"
            (assoc-in durable-ledgers ["n2" 2 :emptied-at] (ns-at 32))]]]
    (testing defect
      (let [result (check-kill-run :durable #{:kill} durable-ops durable-final ledgers)]
        (is (= #{:kills} (refused-by result)) (pr-str result))))))

(deftest durable-coverage-needs-one-corroborated-whole-group
  (testing "all members killed individually does not exercise a whole crash"
    (let [ledgers (-> kill-ledgers
                      (assoc-in ["n1" 3 :emptied-at] (ns-at 22))
                      (assoc-in ["n3" 1 :emptied-at] (ns-at 33))
                      (assoc-in ["n2" 0 :normal] (observed 1 7))
                      (assoc-in ["n3" 0 :normal] (observed 1 7)))
          result (check-kill-run :durable #{:kill} kill-ops final-ops ledgers)]
      (is (= #{:kills} (refused-by result)))
      (is (= [] (get-in result [:kills :whole-groups])))
      (is (= {:nodes #{}, :kinds #{}, :whole-groups #{:all-nodes}} (get-in result [:kills :missing-coverage])))
      (is (true? (:valid? (check-kill-run :durable #{:kill :partition} kill-ops final-ops ledgers))))))
  (doseq [[defect ops ledgers]
          [["a duplicate target" (assoc-in durable-ops [1 :value :kills 2] (first (:kills whole))) durable-ledgers]
           ["two targets are not a whole group" (update-in durable-ops [1 :value :kills] pop) durable-ledgers]
           ["a missing exit" durable-ops (update-in durable-ledgers ["n3" 0] dissoc :status)]
           ["a signal outside the group operation" (assoc-in durable-ops [0 :time] 10) durable-ledgers]
           ["a replacement after the last signal but before group exit collection"
            (-> durable-ops (assoc-in [1 :time] 12) (assoc-in [2 :time] 12))
            (assoc-in durable-ledgers ["n1" 1 :started] 11500000000)]]]
    (testing defect
      (let [result (check-kill-run :durable #{:kill} ops durable-final ledgers)]
        (is (false? (get-in result [:kills :valid?])) (pr-str result))
        (is (= [] (get-in result [:kills :whole-groups]))))))
  (testing "changing the history label cannot authorize a group in replicated mode"
    (let [result (check-kill-run #{:kill} durable-ops durable-final durable-ledgers)]
      (is (false? (get-in result [:kills :valid?])))
      (is (= [] (get-in result [:kills :whole-groups])))
      (is (some #(= [:kill-group :invalid-result] ((juxt :f :reason) %))
                (get-in result [:kills :history-errors]))))))

(deftest whole-group-members-cannot-return-empty
  (let [ops (assoc-in durable-ops [7 :value :kind] :empty)
        ledgers (update-in durable-ledgers ["n3" 1] assoc :kind :empty, :emptied-at (ns-at 15))
        result (check-kill-run :durable #{:kill} ops durable-final ledgers)]
    (is (= #{:kills} (refused-by result)) (pr-str result))
    (is (= [{:node "n3", :id 1, :reason :emptied-whole-group-return}]
           (get-in result [:kills :return-errors])))))

(deftest actual-durable-group-and-multiple-final-starts-feed-the-checker
  (crash/with-group
    :durable
    (fn [test]
      (spit (store/path! test "n1" "fixture") "retry")
      (doseq [node nodes/names]
        (spit (store/path! test node "auto-normal") "")))
    (fn [test control]
      (let [fault (kill/->CrashFault control nil :durable)
            ops (atom [])
            record! (fn [f invocation run!]
                      (swap! ops conj (nemesis (util/relative-time-nanos) f invocation))
                      (let [value (run!)]
                        (swap! ops conj (nemesis (util/relative-time-nanos) f value))
                        value))
            crash! (fn [f command]
                     (record! f nil #(:value (jnemesis/invoke! fault test {:type :info, :f command}))))
            group (crash! :kill-group :kill-group)
            resume (record! :final-resume :all
                            #(into {} (map (fn [node] [node (jdb/resume! (:db test) test node)])) nodes/names))
            final (crash! :final-start :restart-all)
            deadline (+ (System/nanoTime) 3000000000)]
        (is (= :killed-group (:result group)))
        (is (every? #{:down} (vals resume)))
        (is (= (set nodes/names) (set (map :node (:starts final)))))
        (is (every? #{:kept} (map :kind (:starts final))))
        (is (= 2 (some #(when (= "n1" (:node %)) (:id %)) (:starts final))))
        (doseq [node nodes/names]
          (spit (store/path! test node "report-normal") ""))
        (loop []
          (kill/observe! control test)
          (when (and (< (System/nanoTime) deadline)
                     (not-every? #(-> (db/starts test %) last :normal) nodes/names))
            (Thread/sleep 20)
            (recur)))
        (let [checker (:checker (checker-test-map {:faults #{:pause :kill}, :durability :durable,
                                                   :settle 0, :min-recovery-ok 1} "now"))
              prefix (map-indexed (fn [time op] (assoc (into {} op) :time time)) (history good-history))
              now (util/relative-time-nanos)
              clients [(txn now :invoke 0 read-one) (txn (inc now) :ok 0 read-result)]
              run #(check-run (assoc test :checker checker)
                              (h/history (map (fn [op] (dissoc op :index)) (concat prefix % clients))))]
          (doseq [node nodes/names] (kill/stop! control test node))
          (let [result (run @ops)]
            (is (true? (:valid? result)) (pr-str result))
            (is (= [(mapv (juxt :node :id) (:kills group))] (get-in result [:kills :whole-groups])))
            (is (= (mapv :started (map #(last (db/starts test (:node %))) (:kills group)))
                   (mapv :started (get-in result [:kills :events])))))
          (testing "an actually down member cannot be reported as resumed"
            (let [result (run (assoc-in @ops [3 :value "n2"] :resumed))]
              (is (false? (get-in result [:recovery :valid?])))
              (is (false? (get-in result [:kills :valid?])))))
          (testing "two entries for the same final start are not two repairs"
            (let [result (run (assoc-in @ops [5 :value :starts 1] (first (:starts final))))]
              (is (false? (get-in result [:recovery :valid?])))
              (is (false? (get-in result [:kills :valid?]))))))))))

(defn write-report-fixture!
  "Use the composed checker and Jepsen's artifact writers for run-ci-test."
  [scenario]
  (let [mixed? (= "mixed" scenario)
        invalid? (= "invalid" scenario)
        n3-kill (killed "n3" 0 31 :primary)
        ledgers (cond-> (-> kill-ledgers
                            (assoc-in ["n1" 3 :normal] (observed 25 61))
                            (assoc-in ["n1" 2 :text]
                                      "kv 1: view change, view 1, primary 2, committed 20\n"))
                  invalid? (update-in ["n3" 1] dissoc :normal))
        clients [(txn 13 :invoke 0 read-one) (txn 16 :ok 0 read-result)
                 (txn 23 :invoke 0 read-one) (txn 24 :ok 0 read-result)
                 (txn 30 :invoke 0 read-one) (txn 32 :ok 0 read-result)
                 (txn 38 :invoke 0 read-one) (txn 39 :ok 0 read-result)]
        ops (assoc-in kill-ops [(dec (count kill-ops)) :value] n3-kill)
        ops (if invalid? (filterv #(not= (kill-answers ["n1" 2]) (:value %)) ops) ops)
        mix [(nemesis 13 :start-partition :bridge)
             (nemesis 13 :start-partition [:isolated {"n2" #{"n3"}, "n3" #{"n2"}}])
             (nemesis 14 :pause :one)
             (nemesis 14 :pause {"n2" :paused})
             (nemesis 19 :resume :all)
             (nemesis 19 :resume resumed)
             (nemesis 32 :pause :all)
             (nemesis 32 :pause {"n1" :paused, "n2" :paused, "n3" :down})
             (nemesis 32 :final-stop-partition nil)
             (nemesis 33 :final-stop-partition :network-healed)
             (nemesis 33 :final-resume :all)
             (nemesis 33 :final-resume (assoc resumed "n3" :down))]
        ;; Keep the serial nemesis operations adjacent, including at ties.
        suffix (if mixed?
                 (concat (subvec mix 0 2) (subvec ops 0 2)
                         (subvec mix 2 4) (subvec ops 2 6)
                         (subvec mix 4 6) (subvec ops 6) (subvec mix 6)
                         final-ops clients)
                 (concat ops final-ops clients))
        ;; Jepsen assigns completion times when it records them, but an
        ;; invocation can carry a scheduled time earlier than the previous op.
        history (timed-history (for [op (sort-by :time suffix)]
                                 (if (= (txn 30 :invoke 0 read-one) op)
                                   (assoc op :time 28)
                                   op)))
        faults (if mixed? #{:partition :pause :kill} #{:kill})
        test (checker-test-map {:faults faults, :settle 1, :min-recovery-ok 1} "run")]
    (write-files! test (ledger-files ledgers))
    (let [results (check-run test history)
          completed (assoc test :results results, :history history)]
      (when-not (= (not invalid?) (:valid? results))
        (throw (ex-info "Unexpected verdict for reporter fixture" results)))
      (store/write-history! completed)
      (store/write-results! completed))))

(deftest kills-distinguish-quorum-service-from-replica-return
  (let [results (check-kills kill-ledgers)
        episode (fn [key kind seconds normal]
                  (assoc (dissoc (kill-answers key) :result)
                         :kind kind, :started (ns-at seconds), :normal normal))]
    (is (true? (:valid? results)) (pr-str results))
    (is (= #{} (refused-by results)))
    (is (= #{} (set (keys (select-keys (check good-history good-servers)
                                     [:kills :rejoined])))))
    (is (= [(episode ["n1" 0] :kept 18 nil)
            (episode ["n1" 2] :empty 23 (observed 24 61))
            (episode ["n2" 0] :kept 28 (observed 29 78))
            (episode ["n3" 0] :empty 34 (observed 35 89))]
           (get-in results [:kills :events])))
    (is (= (ns-at 39) (get-in results [:rejoined :load-end])))
    (is (= {:valid? true, :cutoff (ns-at 36), :ok 1}
           (select-keys (:recovery results) [:valid? :cutoff :ok])))))

(deftest kill-process-evidence-is-mandatory
  (doseq [[defect ledgers verdict]
          [["unsolicited exit 0" (assoc-in kill-ledgers ["n3" 1 :end] :unexpected) :servers]
           ["unsolicited exit 137" (update-in kill-ledgers ["n3" 1] assoc :end :unexpected :status 137) :servers]
           ["a kill completion cannot excuse exit 0" (assoc-in kill-ledgers ["n1" 0 :status] 0) :servers]
           ["missing wait status" (update-in kill-ledgers ["n1" 0] dissoc :status) :servers]
           ["missing old log" (assoc-in kill-ledgers ["n1" 0 :text] ::missing) :servers]
           ["sanitizer report in an older start" (assoc-in kill-ledgers ["n1" 0 :text] "ERROR: AddressSanitizer: bad fixture\n") :servers]
           ["retry label without specific registration failure" (assoc-in kill-ledgers ["n1" 1 :text] "ENOMEM") :servers]
           ["retry assigned to an exit with the wrong status" (assoc-in kill-ledgers ["n1" 1 :status] 2) :servers]
           ["missing node ledger" (dissoc kill-ledgers "n2") :servers]
           ["failed retry left as final attempt" (update kill-ledgers "n1" subvec 0 2) :servers]
           ["no NORMAL before the end of load" (update-in kill-ledgers ["n3" 1] dissoc :normal) :rejoined]
           ["NORMAL first seen at load end" (assoc-in kill-ledgers ["n3" 1 :normal] (observed 39 89)) :rejoined]
           ["NORMAL first seen after load end" (assoc-in kill-ledgers ["n3" 1 :normal] (observed 40 89)) :rejoined]
           ["set-aside log in an older attempt" (assoc-in kill-ledgers ["n1" 2 :aside] ["log.0123456789abcdef"]) :kills]
           ["missing set-aside observation" (assoc-in kill-ledgers ["n1" 2 :aside] nil) :kills]]]
    (testing defect
      (let [results (check-kills ledgers)]
        (is (false? (:valid? results)) (pr-str results))
        (is (false? (get-in results [verdict :valid?])) (pr-str results))
        (is (true? (get-in results [:elle :valid?])))
        (is (true? (get-in results [:recovery :valid?])))))))

(deftest kill-budget-uses-signal-time-not-eventual-recovery-or-the-gate
  (let [ledgers (assoc-in kill-ledgers ["n1" 3 :normal] (observed 27 61))
        ops (mapv #(if (= (kill-answers ["n2" 0]) (:value %))
                     (assoc-in % [:value :allowed?] true) %)
                  kill-ops)
        results (check-kill-run #{:kill} ops final-ops ledgers)]
    (is (= #{:kills} (refused-by results)) (pr-str results))
    (is (= [{:node "n2", :id 0, :at (ns-at 26), :peers ["n1"]}]
           (get-in results [:kills :ineligible])))
    (is (= (observed 27 61) (get-in results [:kills :events 1 :normal]))))
  (testing "a down member does not qualify before its next launch"
    (let [ops (vec (concat (subvec kill-ops 0 10)
                           (fault 22 22 :kill-one (killed "n2" 0 22 :backup))
                           (subvec kill-ops 10 12) (subvec kill-ops 14)))
          ledgers (assoc-in kill-ledgers ["n2" 0 :at] (ns-at 22))
          results (check-kill-run #{:kill} ops final-ops ledgers)]
      (is (= #{:kills} (refused-by results)) (pr-str results))
      (is (= [{:node "n2", :id 0, :at (ns-at 22), :peers ["n1"]}]
             (get-in results [:kills :ineligible]))))))

(deftest incomplete-kill-evidence-is-not-a-return
  (testing "a signal in the ledger without its completion"
    (let [ops (filterv #(not= (kill-answers ["n1" 0]) (:value %)) kill-ops)
          results (check-kill-run #{:kill} ops final-ops kill-ledgers)
          event (first (get-in results [:kills :events]))]
      (is (false? (get-in results [:kills :valid?])))
      (is (= {:node "n1", :id 0, :at (ns-at 15), :role :unknown}
             (select-keys event [:node :id :at :role])))))
  (testing "a retry must be part of the same restart operation"
    (let [result (check-kills (assoc-in kill-ledgers ["n1" 1 :started] 15500000000))]
      (is (false? (get-in result [:kills :valid?])))
      (is (= #{["n1" 2]} (get-in result [:kills :unmatched-starts])))))
  (testing "a launch without its own completion cannot appear in the kill event"
    (let [ops (filterv #(not= (started "n1" 2 :kept) (:value %)) kill-ops)
          result (:kills (check-kill-run #{:kill} ops final-ops kill-ledgers))]
      (is (= #{["n1" 2]} (:unmatched-starts result)))
      (is (nil? (get-in result [:events 0 :started])))))
  (testing "a missing retry generation leaves a gap even if the successful retry is recorded"
    (let [results (check-kills (assoc-in kill-ledgers ["n1" 1] nil))]
      (is (false? (get-in results [:kills :valid?])))
      (is (nil? (get-in results [:kills :events 0 :started])))))
  (testing "a conflicting claim is not a second delivered kill"
    (let [ops (mapv #(if (= (kill-answers ["n2" 0]) (:value %))
                       (assoc-in % [:value :id] 9) %) kill-ops)
          result (:kills (check-kill-run #{:kill} ops final-ops kill-ledgers))]
      (is (= #{["n2" 0] ["n2" 9]} (:unmatched-kills result)))
      (is (= [0] (mapv :id (filter #(= "n2" (:node %)) (:events result)))))
      (is (false? (:valid? result)))))
  (testing "a later generation cannot supply a missing restart or NORMAL"
    (let [ledgers (assoc-in kill-ledgers ["n1" 2] nil)
          results (check-kills ledgers)
          event (first (get-in results [:kills :events]))]
      (is (false? (get-in results [:kills :valid?])))
      (is (= (ns-at 15) (:at event)))
      (is (nil? (:started event)))
      (is (nil? (:normal event)))))
  (testing "a kill result must have its own attributable SIGKILL exit"
    (let [ledgers (update-in kill-ledgers ["n1" 0] dissoc :at :end)
          results (check-kills ledgers)]
      (is (false? (get-in results [:servers :valid?])))
      (is (false? (get-in results [:kills :valid?])))
      (is (= (ns-at 15) (get-in results [:kills :events 0 :at]))))))

(deftest standalone-kills-need-all-targets-and-both-disk-treatments
  (doseq [[defect ops final ledgers missing]
          [["refused target and no-op restart don't cover that target"
            (into (subvec kill-ops 0 (- (count kill-ops) 2))
                  (concat (fault 30 31 :kill-one {:result :refused, :node "n3", :reason :peers-ineligible})
                          (fault 31 32 :restart-one {:result :noop, :reason :none-down})))
            (fault 33 35 :final-start {:result :all-started, :starts []})
            (assoc kill-ledgers "n3" [{:kind :new, :end :term, :status 0}])
            {:nodes #{"n3"}, :kinds #{}}]
           ["only retained logs"
            (mapv #(if (= :empty (get-in % [:value :kind])) (assoc-in % [:value :kind] :kept) %) kill-ops)
            (assoc-in final-ops [1 :value :starts 0 :kind] :kept)
            (-> kill-ledgers (assoc-in ["n1" 3 :kind] :kept) (assoc-in ["n3" 1 :kind] :kept))
            {:nodes #{}, :kinds #{:empty}}]]]
    (testing defect
      (let [standalone (check-kill-run #{:kill} ops final ledgers)
            mixed (check-kill-run #{:kill :partition} ops final ledgers)]
        (is (= #{:kills} (refused-by standalone)) (pr-str standalone))
        (is (= missing (get-in standalone [:kills :missing-coverage])))
        (is (true? (:valid? mixed)) (pr-str mixed))))))

(deftest final-start-must-succeed-in-a-kill-run
  (doseq [final [(pop final-ops)
                 (subvec final-ops 1)
                 (assoc-in final-ops [1 :error] "failed to start")]]
    (let [results (check-kill-run #{:kill} kill-ops final kill-ledgers)]
      (is (false? (:valid? results)))
      (is (= #{:final-start} (get-in results [:recovery :missing-cleanup])))))
  (testing "an all-started result while the last target is down"
    (let [final (assoc-in final-ops [1 :value] {:result :all-started, :starts []})
          ledgers (update kill-ledgers "n3" pop)
          results (check-kill-run #{:kill} kill-ops final ledgers)]
      (is (false? (:valid? results)))
      (is (false? (get-in results [:kills :valid?])))
      (is (= [{:f :final-start, :time (ns-at 35), :reason :node-not-running}]
             (get-in results [:kills :history-errors]))))))

(deftest final-repairs-use-their-order-and-the-actual-down-state
  (let [resume (nemesis 30 :final-resume (assoc resumed "n3" :down))
        ops (into (subvec kill-ops 0 (- (count kill-ops) 2))
                  (concat [(nemesis 29 :final-resume :all) resume] (take-last 2 kill-ops)))
        result (check-kill-run #{:kill :pause} ops final-ops kill-ledgers)]
    (is (false? (get-in result [:kills :valid?])))
    (is (= ["n3"] (get-in result [:kills :history-errors 0 :not-down]))))
  (let [late-heal [(nemesis 36 :final-stop-partition nil) (nemesis 37 :final-stop-partition :network-healed)]
        result (check-history {:faults #{:kill :partition}, :settle 1, :min-recovery-ok 1}
                              (timed-history (concat kill-ops final-ops late-heal
                                                     [(txn 38 :invoke 0 read-one) (txn 39 :ok 0 read-result)]))
                              (ledger-files kill-ledgers))]
    (is (false? (get-in result [:recovery :valid?])))
    (is (= [:final-stop-partition :final-start] (get-in result [:recovery :out-of-order])))))

(defn- exercise-kill-package [report-normal?]
  (with-store
    (fn []
      (let [binary (io/file store/base-dir "kv-fixture")
            signals (atom [])
            network (atom [])]
        (spit binary crash/script)
        (.setExecutable binary true)
        (with-redefs [db/await-group! (fn [& _])
                      db/start-sampler! (fn [& _])
                      nodes/enter (constantly [])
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
                                      (when (and report-normal? (= :final-start (:f op))
                                                 (= :all-started (get-in op [:value :result])))
                                        (spit (store/path! test "n1" "report-normal") ""))
                                      ; on-update handles updates instead of
                                      ; forwarding them to the load generator.
                                      (update g :gen gen/update test ctx op))
                                    %))
                         jepsen/prepare-test)
                test (assoc test :sessions (zipmap (:nodes test) (repeat (:remote test))))
                server (:db test)]
            (try
              (spit (store/path! test "n1" "auto-normal") "")
              (spit (store/path! test "n1" "fixture") "retry")
              (doseq [node nodes/names] (jdb/setup! server test node))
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
                  (is (= {:result :all-started, :starts [{:node "n1", :id 2, :kind :kept}]}
                         (:value start)))
                  (is (<= (:time (nth finals 4)) (:started revived) (:time start)))
                  (if report-normal?
                    (do (is (< (:time start) (get-in revived [:normal :time])
                               (:time (last (h/client-ops ops)))))
                        (is (= 7 (get-in revived [:normal :committed]))))
                    (is (nil? (:normal revived))))
                  (is (not-any? #(< (:index (first finals)) (:index %) (:index start)) (h/client-ops ops)))
                  (is (= :heal (last @network)))
                  (is (some #(= [:kill "-CONT"] (take 2 %)) @signals))
                  (doseq [node nodes/names] (jdb/teardown! server test node))
                  (let [results (check-run run ops)
                        event (merge (dissoc (:value killed) :result)
                                     (select-keys revived [:kind :started])
                                     {:normal (:normal revived)})]
                    (is (= report-normal? (:valid? results)) (pr-str results))
                    (is (= (if report-normal? #{} #{:rejoined}) (refused-by results)))
                    (is (= [event] (get-in results [:kills :events]))))))
              (finally
                (doseq [node nodes/names] (jdb/teardown! server test node))))))))))

(deftest actual-package-heals-resumes-and-starts-before-load
  (testing "a retained return after the specific failed launch"
    (exercise-kill-package true))
  (testing "continued client success without a NORMAL observation"
    (exercise-kill-package false)))
