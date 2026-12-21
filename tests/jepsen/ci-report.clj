;; Check the fresh status receipt against the stored verdict. Everything else
;; is diagnostic: in particular, a fault's effects are not a second checker.
(require '[clojure.edn :as edn]
         '[clojure.java.io :as io]
         '[clojure.string :as str])
(import '(java.io PushbackReader StringReader))

(def verdicts {"0" true, "1" false, "2" :unknown})
(def nodes ["n1" "n2" "n3"])
;; Invocation and completion can both be :info. The repair's return value,
;; unlike the invocation's nil or :all, confirms that all nodes were repaired.
(def fault-ops {"partition" [:start-partition :stop-partition :final-stop-partition :network-healed]
                "pause"     [:pause :resume :final-resume (zipmap nodes (repeat :resumed))]})

(def eof (Object.))

(defn read-one [reader readers]
  (with-open [r (PushbackReader. reader)]
    (let [opts {:eof eof :readers readers :default tagged-literal}
          value (edn/read opts r)]
      (when (or (identical? eof value) (not (identical? eof (edn/read opts r))))
        (throw (ex-info "Expected exactly one EDN form" {})))
      value)))

(defn check-verdict! [run status]
  (let [results (read-one (io/reader (io/file run "results.edn")) {})]
    (when-not (and (map? results) (= (verdicts status) (:valid? results)))
      (throw (ex-info "results.edn verdict doesn't match the Jepsen receipt"
                      {:status status :expected (verdicts status)
                       :valid? (:valid? results)})))
    results))

(defn diagnostic! [path report!]
  (try
    (report!)
    (catch Exception _
      (printf "%s: unavailable or malformed\n" path))))

(defn history [file]
  ;; Jepsen writes one prn form per line, in history (not scheduled-time) order.
  (with-open [r (io/reader file)]
    (mapv (fn [line]
            (let [{:keys [time process f type] :as op}
                  (read-one (StringReader. line) {'jepsen.history.Op identity})]
              (when-not (and (map? op) (nat-int? time) (keyword? f)
                             (or (nat-int? process) (= :nemesis process))
                             (#{:invoke :ok :fail :info} type))
                (throw (ex-info "Not a Jepsen operation" {})))
              op))
          (line-seq r))))

(defn client-spans [ops]
  (loop [[op & more] ops, pending {}, spans []]
    (if-let [{:keys [process time type f]} op]
      (cond
        (= :nemesis process) (recur more pending spans)
        (= :invoke type) (recur more (assoc pending process op) spans)
        :else (let [inv (pending process)]
                (recur more (dissoc pending process)
                       (cond-> spans
                         (and inv (= f (:f inv)) (<= (:time inv) time))
                         (conj (assoc op :begin (:time inv)))))))
      spans)))

(defn successful? [op]
  (and (#{:info :ok} (:type op)) (nil? (:error op)) (nil? (:exception op))))

(defn seconds [ns] (/ (double ns) 1e9))

(defn print-span! [{:keys [begin time process type]}]
  (printf "client %d %s %.3fs to %.3fs (%.3fs)\n"
          process type (seconds begin) (seconds time) (seconds (- time begin))))

(defn report-window! [fault start stop clients]
  ;; Only count time when the start had completed and the stop hadn't begun.
  ;; A slow operation can overlap both faults, without either causing the delay.
  (let [spans (filter (fn [{:keys [begin time]}] (and (< begin stop) (<= start time)))
                      clients)
        completed (filter #(< (:time %) stop) spans)
        counts (frequencies (map :type completed))
        ok-times (sort (map :time (filter #(= :ok (:type %)) completed)))
        gap (apply max (map (fn [[a b]] (- b a))
                            (partition 2 1 (concat [start] ok-times [stop]))))]
    (printf "%s active %.3fs to %.3fs (relative to run)\n"
            fault (seconds start) (seconds stop))
    (printf "  completed while active: :ok=%d :fail=%d :info=%d\n"
            (counts :ok 0) (counts :fail 0) (counts :info 0))
    (doseq [op (take 3 (filter #(#{:fail :info} (:type %)) completed))]
      (print "    ")
      (print-span! op))
    (when (seq spans)
      (print "  longest overlapping operation: ")
      (print-span! (apply max-key #(- (:time %) (:begin %)) spans)))
    (printf "  longest gap with no :ok: %.3fs\n" (seconds gap))))

(defn incomplete-window! [fault start]
  (printf "%s active from %.3fs; incomplete (no confirmed stop)\n"
          fault (seconds start)))

(defn report-fault! [fault nemesis clients]
  (let [[start-op stop-op final-op repaired] (fault-ops fault)
        repairs #{stop-op final-op}
        ops (conj repairs start-op)
        events (filter (fn [[inv _]] (ops (:f inv))) nemesis)]
    (when-not (some (fn [[inv _]] (= start-op (:f inv))) events)
      (printf "%s: no start in history\n" fault))
    (loop [[[inv done] & more] events, start nil]
      (cond
        (= start-op (:f inv))
        (do (when start (incomplete-window! fault start))
            (let [started (when (successful? done) (:time done))]
              (when-not started
                (printf "%s at %.3fs; start incomplete or unsuccessful\n"
                        fault (seconds (:time inv))))
              (recur more started)))

        (repairs (:f inv))
        (let [confirmed? (and (successful? done) (= repaired (:value done)))]
          (cond
            (not confirmed?)
            (printf "%s %s at %.3fs; %s\n" fault (:f inv) (seconds (:time inv))
                    (if done "unsuccessful" "no completion"))

            (= final-op (:f inv))
            (printf "%s %s confirmed at %.3fs\n" fault final-op (seconds (:time done))))
          (when start
            (if (and confirmed? (<= start (:time inv)))
              (report-window! fault start (:time inv) clients)
              (incomplete-window! fault start)))
          (recur more nil))

        start (incomplete-window! fault start)))))

(defn report-history! [ops faults]
  (let [clients (client-spans ops)
        ;; On the single nemesis worker both invocation and completion are
        ;; usually :info, and no new invocation comes before a completion.
        nemesis (for [[inv done] (partition-all 2 (filter #(= :nemesis (:process %)) ops))]
                  [inv (when (and (= (:f inv) (:f done)) (<= (:time inv) (:time done)))
                         done)])]
    (doseq [fault faults]
      (report-fault! fault nemesis clients))))

(defn report-progress! [run ops]
  (diagnostic! "comparison evidence"
    (fn []
      (load-file (.getPath (io/file (.getParentFile (io/file *file*)) "ci-progress.clj")))
      ((resolve 'vsr.ci-progress/report!) run ops))))

(defn report-log! [run node]
  (let [path (str node "/server.log")]
    (diagnostic! path
      (fn []
        (with-open [r (io/reader (io/file run path))]
          (let [changes (filter #(re-matches #"kv \d+: view change, view \d+, primary \d+, committed \d+" %)
                                (line-seq r))
                examples (vec (take 3 changes))]
            (printf "%s: %d view-change entries (untimed)\n" path (count changes))
            (doseq [line examples] (println (str "  " line)))))))))

(let [[dir status faults :as args] *command-line-args*
      faults (when (and faults (not= "none" faults)) (str/split faults #"," -1))]
  (when-not (and (= 3 (count args)) (contains? verdicts status) (every? fault-ops faults))
    (throw (ex-info "Usage: ci-report.clj STORE/LATEST 0|1|2 FAULTS|none" {})))
  (let [run (io/file dir)
        {:keys [valid? outcomes]} (check-verdict! run status)]
    (printf "Jepsen status %s (:valid? %s)\n" status valid?)
    (println "Client outcomes:"
             (apply format ":ok=%s :fail=%s :info=%s"
                    (for [k [:ok :fail :info]
                          :let [n (get outcomes k)]]
                      (if (nat-int? n) n "unavailable"))))
    (when (seq faults)
      (let [ops (diagnostic! "history.edn" #(history (io/file run "history.edn")))]
        (when ops (diagnostic! "history.edn" #(report-history! ops faults)))
        (when (and (some #{"partition"} faults) (= "1" (System/getenv "VSR_JEPSEN_PROGRESS_TRACE")))
          (report-progress! run ops))))
    (doseq [node nodes]
      (report-log! run node))))
