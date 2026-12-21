;; Check the fresh status receipt against the stored verdict. Everything else
;; is diagnostic: in particular, a fault's effects are not a second checker.
(require '[clojure.edn :as edn]
         '[clojure.java.io :as io]
         '[clojure.string :as str])
(import '(java.io PushbackReader StringReader))

(def verdicts {"0" true, "1" false, "2" :unknown})
(def nodes ["n1" "n2" "n3"])
(def partition-ops #{:start-partition :stop-partition :final-stop-partition})
(def resumed (zipmap nodes (repeat :resumed)))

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

(defn report-pause! [nemesis clients]
  (let [fault "pause"
        start-op :pause, final-op :final-resume, repairs #{:resume final-op}
        events (for [[inv done] (partition-all 2 (remove #(partition-ops (:f %)) nemesis))]
                 [inv (when (and (= (:f inv) (:f done)) (<= (:time inv) (:time done))) done)])]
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
        (let [confirmed? (and (successful? done) (= resumed (:value done)))]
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

(defn partition-invocation? [{:keys [f type value] :as op}]
  ;; The single nemesis worker records both halves as :info. Only the
  ;; invocation carries the requested target (start) or nil (repair).
  (or (= :invoke type)
      (and (successful? op)
           (if (= :start-partition f) (keyword? value) (nil? value)))))

(defn partition-pairs [nemesis]
  (loop [[op & more] (filter #(partition-ops (:f %)) nemesis), pairs []]
    (cond
      (nil? op) pairs
      (not (partition-invocation? op)) (recur more (conj pairs [nil op]))
      :else (let [[[done & extra] remaining] (split-with (complement partition-invocation?) more)]
              (recur remaining
                     (conj pairs [op (when (and done (empty? extra) (= (:f op) (:f done))
                                               (<= (:time op) (:time done)))
                                       done)]))))))

(defn cut-confirmed? [done]
  (let [v (:value done)]
    (and (successful? done) (vector? v) (= 2 (count v))
         (= :isolated (first v)) (map? (second v)) (seq (second v)))))

(defn report-partitions! [nemesis clients weights]
  (let [fault "partition"
        {:keys [windows heal]}
        (loop [[[inv done :as pair] & more] (partition-pairs nemesis),
               pending nil, uncertain? false, windows []]
          (cond
            (nil? pair) {:windows (cond-> windows pending (conj pending))}

            (nil? inv)
            (do (printf "partition %s at %.3fs; unpaired history event\n"
                        (:f done) (seconds (:time done)))
                (recur more nil true (cond-> windows pending (conj pending))))

            (= :start-partition (:f inv))
            (let [start (when (cut-confirmed? done) (:time done))
                  uncertain? (or uncertain? (some? pending))]
              (when-not start
                (printf "partition %s at %.3fs; start incomplete or unsuccessful\n"
                        (:value inv) (seconds (:time inv))))
              ;; Cuts add to the existing filter. A start cannot disambiguate
              ;; an earlier cut whose repair was missing or unconfirmed.
              (recur more {:target (or (:value inv) :unknown) :start start :overlap? uncertain?}
                     uncertain?
                     (cond-> windows pending (conj pending))))

            :else
            (let [confirmed? (and (successful? done) (= :network-healed (:value done)))
                  final? (= :final-stop-partition (:f inv))
                  window (when pending
                           (cond-> pending
                             (and confirmed? (not uncertain?) (:start pending)
                                  (<= (:start pending) (:time inv)))
                             (assoc :stop (:time inv))))
                  windows (cond-> windows window (conj window))]
              (cond
                (not confirmed?) (printf "partition %s at %.3fs; %s\n"
                                         (:f inv) (seconds (:time inv))
                                         (if done "unsuccessful" "no completion"))
                final? (printf "partition %s confirmed at %.3fs\n" (:f inv) (seconds (:time done))))
              (if (and final? confirmed? (empty? more))
                {:windows windows :heal (:time done)}
                (recur more nil (not confirmed?) windows)))))
        by-target (group-by :target windows)]
    (when (empty? windows) (println "partition: no start in history"))
    (doseq [{:keys [target start stop overlap?]} windows :when start]
      (cond
        stop (report-window! fault start stop clients)
        overlap? (printf "partition %s at %.3fs; active interval unknown (prior cut not confirmed repaired)\n"
                         target (seconds start))
        :else (incomplete-window! fault start)))
    (let [targets (into (sorted-map)
                        (for [target (into (set (keys weights)) (keys by-target))
                              :let [cuts (get by-target target)
                                    durations (sort (keep (fn [{:keys [start stop]}]
                                                            (when stop (- stop start))) cuts))]]
                          [target {:requested (count cuts) :confirmed (count durations)
                                   :duration-ns (vec (concat durations (repeat (- (count cuts) (count durations)) :unknown)))}]))]
      (doseq [[target {:keys [requested confirmed duration-ns]}] targets]
        (printf "partition %s: requested=%d confirmed=%d durations=[%s]\n"
                target requested confirmed
                (str/join " " (map #(if (= :unknown %) "unknown" (format "%.3fs" (seconds %))) duration-ns))))
      {:heal heal :targets targets :bridges (filter :stop (get by-target :bridge))})))

(defn report-history! [ops faults weights]
  (let [clients (client-spans ops)
        nemesis (filter #(= :nemesis (:process %)) ops)]
    (when (some #{"pause"} faults) (report-pause! nemesis clients))
    (when (some #{"partition"} faults) (report-partitions! nemesis clients weights))))

(defn comparison-options! [run]
  (diagnostic! "comparison-options.edn"
    (fn []
      (let [options (read-one (io/reader (io/file run "comparison-options.edn")) {})
            weights (:partition-weights options)]
        (when-not (and (map? weights) (seq weights) (every? keyword? (keys weights))
                       (every? pos-int? (vals weights)))
          (throw (ex-info "Missing partition weights" {})))
        (println "comparison options:" (pr-str options))
        options))))

(defn report-progress! [run windows]
  (diagnostic! "comparison evidence"
    (fn []
      (load-file (.getPath (io/file (.getParentFile (io/file *file*)) "ci-progress.clj")))
      ((resolve 'vsr.ci-progress/report!) run windows))))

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

(let [[dir status faults observations :as args] *command-line-args*
      faults (when (and faults (not= "none" faults)) (str/split faults #"," -1))]
  (when-not (and (<= 3 (count args) 4) (contains? verdicts status)
                 (every? #{"partition" "pause"} faults))
    (throw (ex-info "Usage: ci-report.clj STORE/LATEST 0|1|2 FAULTS|none [OBSERVATIONS]" {})))
  (let [run (io/file dir)
        {:keys [valid? outcomes recovery]} (check-verdict! run status)]
    (printf "Jepsen status %s (:valid? %s)\n" status valid?)
    (println "Client outcomes:"
             (apply format ":ok=%s :fail=%s :info=%s"
                    (for [k [:ok :fail :info]
                          :let [n (get outcomes k)]]
                      (if (nat-int? n) n "unavailable"))))
    (let [summary
          (when (seq faults)
            (println "recovery checker:" (if (map? recovery) (pr-str recovery) "unavailable"))
            (let [trace? (and (some #{"partition"} faults) (= "1" (System/getenv "VSR_JEPSEN_PROGRESS_TRACE")))
                  options (when trace? (comparison-options! run))
                  ops (diagnostic! "history.edn" #(history (io/file run "history.edn")))
                  windows (when ops (diagnostic! "history.edn" #(report-history! ops faults (:partition-weights options))))]
              (when trace?
                (when-not windows (println "partition windows: unknown (history unavailable)"))
                (merge {:targets (or (:targets windows) {:unknown :no-partition-history})
                        :weights (or (:partition-weights options) :unknown)
                        :recovery (if (map? recovery)
                                    (select-keys recovery [:valid? :ok :fail :info :incomplete])
                                    :unknown)}
                       (or (report-progress! run (assoc windows :partition-only? (= ["partition"] faults)))
                           {:unknown :comparison-report-unavailable})))))]
      (when observations
        (diagnostic! observations
          #(spit observations (str (pr-str (or summary {:unknown :not-requested})) "\n")))))
    (doseq [node nodes]
      (report-log! run node))))
