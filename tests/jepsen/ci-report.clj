;; Check the fresh status receipt against the stored verdict. Everything else
;; is diagnostic: in particular, a fault's effects are not a second checker.
(require '[clojure.edn :as edn]
         '[clojure.java.io :as io]
         '[clojure.string :as str])
(import '(java.io PushbackReader StringReader))

(def verdicts {"0" true, "1" false, "2" :unknown})
(def nodes ["n1" "n2" "n3"])
(def partition-ops #{:start-partition :stop-partition :final-stop-partition})
(def pause-ops #{:pause :resume :final-resume})
(def attempt-key (juxt :node :id))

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

(defn pause-invocation? [op]
  (and (pause-ops (:f op))
       (or (= :invoke (:type op)) (and (successful? op) (keyword? (:value op))))))

(defn pause-pairs [nemesis]
  ;; Both halves normally use :info; only the request names a target. Pair
  ;; adjacent events of the single worker, even with other packages enabled.
  (for [[inv done] (partition 2 1 (concat nemesis [nil]))
        :when (pause-invocation? inv)]
    [inv (when (and (= (:f inv) (:f done)) (not (pause-invocation? done))
                    (<= (:time inv) (:time done)))
           done)]))

(defn node-results? [op allowed]
  (let [v (:value op)]
    (and (successful? op) (map? v) (seq v)
         (every? (set nodes) (keys v)) (every? allowed (vals v)))))

(defn report-pause-window! [{:keys [start targets]} stop clients kills]
  (if-let [kill (first (sort-by :at (filter #(and (targets (:node %)) (nat-int? (:at %))
                                                 (<= start (:at %)) (or (nil? stop) (< (:at %) stop)))
                                           kills)))]
    (do (printf "pause target set interrupted by kill of %s at %.3fs\n" (:node kill) (seconds (:at kill)))
        (report-window! "pause" start (:at kill) clients))
    (if stop (report-window! "pause" start stop clients) (incomplete-window! "pause" start))))

(defn killed-at? [kills node time]
  (some (fn [{:keys [at started] target :node}]
          (and (= node target) (nat-int? at) (nat-int? started) (<= at time) (< time started)))
        kills))

(defn report-pause! [nemesis clients kills mixed?]
  (let [events (pause-pairs nemesis)]
    (when-not (some (fn [[inv _]] (= :pause (:f inv))) events)
      (println "pause: no start in history"))
    (loop [[[inv done] & more] events, paused nil]
      (cond
        (= :pause (:f inv))
        (do (when paused (incomplete-window! "pause" (:start paused)))
            (let [targets (when (node-results? done (if mixed? #{:paused :down} #{:paused}))
                            (set (keep (fn [[node state]] (when (= :paused state) node)) (:value done))))]
              (cond
                (nil? targets) (printf "pause at %.3fs; start incomplete or unsuccessful\n" (seconds (:time inv)))
                (empty? targets) (printf "pause at %.3fs; no server paused (target down)\n" (seconds (:time done))))
              (recur more (when (seq targets) {:start (:time done) :targets targets}))))

        inv
        (let [result (when (map? (:value done)) (:value done))
              down (sort (keep (fn [[node state]] (when (= :down state) node)) result))
              confirmed? (and (node-results? done (if mixed? #{:resumed :down} #{:resumed}))
                              (= (set nodes) (set (keys result)))
                              (every? #(killed-at? kills % (:time done)) down))]
          (cond
            (not confirmed?)
            (printf "pause %s at %.3fs; %s\n" (:f inv) (seconds (:time inv))
                    (if done "unsuccessful" "no completion"))

            (= :final-resume (:f inv))
            (printf "pause %s confirmed at %.3fs%s\n" (:f inv) (seconds (:time done))
                    (if (seq down) (str " (down, not resumed: " (str/join ", " down) ")") "")))
          (when paused
            (report-pause-window! paused (when (and confirmed? (<= (:start paused) (:time inv))) (:time inv))
                                  clients kills))
          (recur more nil))

        paused (report-pause-window! paused nil clients kills)))))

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

(defn report-partitions! [nemesis clients]
  (let [fault "partition"
        windows
        (loop [[[inv done :as pair] & more] (partition-pairs nemesis),
               pending nil, uncertain? false, windows []]
          (cond
            (nil? pair) (cond-> windows pending (conj pending))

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
              (recur more nil (not confirmed?) windows))))]
    (when (empty? windows) (println "partition: no start in history"))
    (doseq [{:keys [target start stop overlap?]} windows :when start]
      (cond
        stop (report-window! fault start stop clients)
        overlap? (printf "partition %s at %.3fs; active interval unknown (prior cut not confirmed repaired)\n"
                         target (seconds start))
        :else (incomplete-window! fault start)))
    (doseq [[target cuts] (sort-by key (group-by :target windows))
            :let [durations (sort (keep (fn [{:keys [start stop]}]
                                          (when stop (- stop start))) cuts))
                  requested (count cuts)
                  confirmed (count durations)]]
      (printf "partition %s: requested=%d confirmed=%d durations=[%s]\n"
              target requested confirmed
              (str/join " " (concat (map #(format "%.3fs" (seconds %)) durations)
                                    (repeat (- requested confirmed) "unknown")))))))

(defn kill-events [{:keys [events unmatched-kills]}]
  ;; The checker can emit an episode for a one-sided claim on a refused run.
  ;; Retain it as an uncertain boundary, never as a confirmed kill.
  (when (and (vector? events) (set? unmatched-kills))
    (map #(assoc % :confirmed? (not (contains? unmatched-kills (attempt-key %)))) events)))

(defn load-matches? [ops {:keys [outcomes rejoined]}]
  (let [clients (remove #(= :nemesis (:process %)) ops)
        counts (frequencies (map :type clients))]
    (and (seq clients)
         (= (:time (last clients)) (:load-end rejoined))
         (every? #(= (get counts % 0) (get outcomes %)) [:ok :fail :info]))))

(defn time-text [ns]
  (format "%.3fs" (seconds ns)))

(defn availability [ok-times start end endpoint]
  (when (and ok-times (nat-int? start) (nat-int? end) (<= start end))
    (let [oks (filter #(and (<= start %) (< % end)) ok-times)
          edges (concat [start] oks [end])
          [a b] (apply max-key (fn [[x y]] (- y x)) (partition 2 1 edges))]
      {:end end, :endpoint endpoint, :ok (count oks), :from a, :to b, :gap (- b a)})))

(defn kill-episodes [events ok-times load-end]
  ;; The checker's next launch skips only documented failed retries. Do not
  ;; borrow NORMAL or a kill time from a different generation.
  (for [[event later] (partition 2 1 (concat events [nil]))
        :when (:confirmed? event)
        :let [{:keys [at started normal]} event
              normal-at (:time normal)
              down (when (and (nat-int? at) (nat-int? started) (< at started)) (- started at))
              next-signal (when (and down (nat-int? (:at later)) (<= started (:at later))) (:at later))
              re-kill (when (:confirmed? later) next-signal)
              elapsed (when (and down (nat-int? normal-at) (nat-int? (:committed normal))
                                 (<= started normal-at) (or (nil? re-kill) (<= normal-at re-kill)))
                        (- normal-at started))
              [end endpoint] (cond
                               (and elapsed load-end (< normal-at load-end)) [normal-at :normal]
                               (and next-signal load-end (<= next-signal load-end))
                               [next-signal (if re-kill :re-killed :uncertain)]
                               (and later (not next-signal)) [nil nil]
                               :else [load-end :load-end])]]
    (assoc event :down down, :elapsed elapsed, :re-killed? (and re-kill (nil? elapsed))
           :late? (and elapsed load-end (>= normal-at load-end))
           :availability (availability ok-times at end endpoint))))

(defn episode-name [{:keys [node id]}]
  (format "%s attempt %s" node id))

(defn report-episode! [{:keys [at role kind down normal elapsed re-killed? late? availability] :as episode}]
  (printf "kill %s (%s) at %s: %s, down %s, %s\n"
          (episode-name episode) role (if (nat-int? at) (time-text at) "unknown signal time")
          (or kind "disk treatment unknown") (if down (time-text down) "unknown (no successful launch timestamp)")
          (cond elapsed (str "start to observed NORMAL " (time-text elapsed)
                             " (committed=" (:committed normal) ")"
                             (when late? " (at/after load end)"))
                re-killed? "NORMAL unobserved (re-killed)"
                down "NORMAL unobserved"
                :else "NORMAL unobserved (no successful launch timestamp)"))
  (if-let [{:keys [end endpoint ok from to gap]} availability]
    (printf "  availability %s to %s (%s): :ok=%d; longest no-:ok gap %s (%s to %s)\n"
            (time-text at) (time-text end)
            (case endpoint
              :normal "observed NORMAL"
              :re-killed "re-killed"
              :uncertain "later signal unconfirmed"
              :load-end "load ended without observed NORMAL during load")
            ok (time-text gap) (time-text from) (time-text to))
    (println "  availability unavailable (no bounded history window)")))

(defn recovery-trend [samples]
  (let [groups (partition-by #(get-in % [:normal :committed]) samples)
        ranges (map (fn [g] (let [times (map :elapsed g)] [(apply min times) (apply max times)])) groups)
        pairs (partition 2 1 ranges)]
    (cond (empty? pairs) "unavailable (need distinct committed counts)"
          (apply = (map :elapsed samples)) "equal durations across observed committed counts"
          (every? (fn [[[_ a] [b _]]] (<= a b)) pairs) "nondecreasing across observed committed counts"
          (every? (fn [[[a _] [_ b]]] (>= a b)) pairs) "nonincreasing across observed committed counts"
          :else "no consistent ordering across observed committed counts")))

(defn report-recovery! [episodes kind]
  (let [of-kind (filter #(= kind (:kind %)) episodes)
        samples (sort-by (juxt #(get-in % [:normal :committed]) :elapsed) (filter :elapsed of-kind))]
    (printf "%s recovery: longest %s; measured=%d, unobserved=%d\n" kind
            (if-let [{:keys [elapsed normal late?] :as episode} (when (seq samples) (apply max-key :elapsed samples))]
              (format "%s (committed=%d, %s)%s" (time-text elapsed) (:committed normal)
                      (episode-name episode) (if late? " (at/after load end)" ""))
              "unavailable")
            (count samples) (- (count of-kind) (count samples)))
    (printf "%s recovery samples (committed, seconds): %s\n" kind
            (if (seq samples)
              (str/join " " (map #(format "(%d, %s)" (get-in % [:normal :committed]) (time-text (:elapsed %))) samples))
              "none"))
    (printf "%s recovery trend: %s\n" kind (recovery-trend samples))))

(defn report-role! [episodes role]
  (let [of-role (filter #(= role (:role %)) episodes)
        windows (filter :availability of-role)
        complete? #(= :normal (get-in % [:availability :endpoint]))]
    (doseq [[label candidates] [["to observed NORMAL" (filter complete? windows)]
                                ["in incomplete windows" (remove complete? windows)]]]
      (printf "%s longest no-:ok gap %s: %s\n" role label
              (if-let [episode (when (seq candidates) (apply max-key #(get-in % [:availability :gap]) candidates))]
                (let [{:keys [gap from to]} (:availability episode)]
                  (format "%s (%s to %s, %s)" (time-text gap) (time-text from) (time-text to) (episode-name episode)))
                "unavailable")))
    (when (< (count windows) (count of-role))
      (printf "%s: %d kill window(s) unavailable\n" role (- (count of-role) (count windows))))))

(defn report-kills! [ops {:keys [kills rejoined] :as results}]
  (let [events (kill-events kills)
        load-end (:load-end rejoined)
        ;; Invocation timestamps may be scheduled in the past. Only the
        ;; recorded completion times enter the gap calculation.
        ok-times (when (and ops (load-matches? ops results))
                   (sort (keep (fn [{:keys [process type time]}]
                                 (when (and (not= :nemesis process) (= :ok type)) time)) ops)))]
    (if (nil? events)
      (println "kill evidence: unavailable or malformed")
      (do
        (when (seq (:unmatched-kills kills))
          (printf "kill evidence: %d unmatched signal(s) or claim(s), excluded from measurements\n"
                  (count (:unmatched-kills kills))))
        (if-not (some :confirmed? events)
          (println "kill evidence: no confirmed kills")
          (let [episodes (->> events (group-by :node) vals
                              (mapcat #(kill-episodes % ok-times load-end)) (sort-by :at))]
            (println "Kill windows use client completions on the history clock; overlapping faults can contribute.")
            (when-not ok-times
              (println "kill availability: history does not match checker load end or client outcomes"))
            (doseq [episode episodes] (report-episode! episode))
            (doseq [kind [:kept :empty]] (report-recovery! episodes kind))
            (doseq [role [:primary :backup :unknown]] (report-role! episodes role))))))))

(defn report-history! [ops faults kills]
  (let [clients (client-spans ops)
        nemesis (filter #(= :nemesis (:process %)) ops)]
    (when (faults "pause")
      (report-pause! nemesis clients (filter :confirmed? (kill-events kills)) (faults "kill")))
    (when (faults "partition") (report-partitions! nemesis clients))))

(defn report-log! [run path]
  (diagnostic! path
    (fn []
      (with-open [r (io/reader (io/file run path))]
        (let [changes (filter #(re-matches #"kv \d+: view change, view \d+, primary \d+, committed \d+" %)
                              (line-seq r))
              examples (vec (take 3 changes))]
          (printf "%s: %d view-change entries (untimed)\n" path (count changes))
          (doseq [line examples] (println (str "  " line))))))))

(defn report-logs! [run node kills?]
  (if kills?
    (let [path (str node "/attempts")
          ids (keep (fn [^java.io.File f]
                      (when (.isDirectory f) (parse-long (.getName f))))
                    (.listFiles (io/file run path)))]
      (if (seq ids)
        (doseq [id (sort ids)] (report-log! run (str path "/" id "/server.log")))
        (printf "%s: no attempt directories\n" path)))
    (report-log! run (str node "/server.log"))))

(let [[dir status plan durability :as args] *command-line-args*
      faults (if (= "none" plan) #{} (set (str/split (or plan "") #"," -1)))]
  (when-not (and (= 4 (count args)) (contains? verdicts status)
                 (every? #{"partition" "pause" "kill"} faults)
                 (#{"replicated" "durable"} durability))
    (throw (ex-info "Usage: ci-report.clj STORE/LATEST 0|1|2 FAULTS|none replicated|durable" {})))
  (let [run (io/file dir)
        {:keys [valid? outcomes recovery kills rejoined] :as results} (check-verdict! run status)]
    (printf "Jepsen status %s (:valid? %s); faults=%s durability=%s\n"
            status valid? plan durability)
    (println "Client outcomes:"
             (apply format ":ok=%s :fail=%s :info=%s"
                    (for [k [:ok :fail :info]
                          :let [n (get outcomes k)]]
                      (if (nat-int? n) n "unavailable"))))
    (when (seq faults)
      (println "recovery checker:" (if (map? recovery) (pr-str recovery) "unavailable"))
      (let [ops (diagnostic! "history.edn" #(history (io/file run "history.edn")))]
        (when ops (diagnostic! "fault windows" #(report-history! ops faults kills)))
        (when (faults "kill")
          (println "kills checker:" (if (map? kills) (pr-str (dissoc kills :events)) "unavailable"))
          (println "rejoined checker:" (if (map? rejoined) (pr-str rejoined) "unavailable"))
          (diagnostic! "kill evidence" #(report-kills! ops results)))))
    (doseq [node nodes]
      (report-logs! run node (faults "kill")))))
