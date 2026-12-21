(ns vsr.ci-progress
  "Temporary diagnostics for the hosted comparison; not a checker."
  (:require [clojure.edn :as edn]
            [clojure.java.io :as io]
            [clojure.string :as str]))

(def ^:private nodes [1 2 3])
(def ^:private ns-per-ms 1000000)

(defn- seconds [ns] (/ (double ns) 1e9))

(defn- interval [base lo hi]
  ;; Round outwards, not to the nearest displayed point.
  (let [lo (Math/floorDiv (long (- lo base)) (long 1000))
        hi (- (Math/floorDiv (long (- base hi)) (long 1000)))]
    (format "[%.6f, %.6f]s" (/ lo 1e6) (/ hi 1e6))))

(defn- wall-offset [{:keys [origin before epoch-ms after]}]
  ;; currentTimeMillis truncates the wall reading to ms; it happened between
  ;; the two monotonic reads. Return the range of history-time minus epoch-ns.
  [(- before origin (* (inc epoch-ms) ns-per-ms))
   (- after origin (* epoch-ms ns-per-ms))])

(defn- calibration [run]
  (try
    (with-open [r (io/reader (io/file run "progress-clock.edn"))]
      (let [anchors (mapv edn/read-string (line-seq r))
            good (fn [{:keys [origin before epoch-ms after]}]
                   (and (every? nat-int? [origin before epoch-ms after])
                        (<= origin before after)))
            [a b] anchors]
        (when (and (<= 1 (count anchors) 2) (every? good anchors)
                   (= :begin (:phase a))
                   (or (nil? b) (and (= :end (:phase b)) (= (:origin a) (:origin b))
                                     (<= (:after a) (:before b)))))
          (let [[[a0 a1] [b0 b1]] (map wall-offset anchors)
                lo (when b (max a0 b0))
                hi (when b (min a1 b1))]
            {:origin (:origin a) :wall (when (and b (<= lo hi)) [lo hi])
             :why (if b "wall anchors disagree" "end wall anchor missing")}))))
    (catch Exception _ nil)))

(defn- tokens [line] (when line (str/split line #" ")))

(defn- uints [n fields]
  (when (and (= n (count fields)) (every? string? fields))
    (let [ns (mapv parse-long fields)]
      (when (every? nat-int? ns) ns))))

(defn- identity-fields? [fields]
  (every? #(and (re-matches #"[0-9]{1,20}" %)
                (try (Long/parseUnsignedLong %) true
                     (catch NumberFormatException _ false)))
          fields))

(defn- trace-row [node line]
  (let [[kind & fields] (tokens line)]
    (case kind
      "C" (when-let [[epoch view before through] (uints 4 fields)]
            (when (< before through)
              {:kind :choice :epoch epoch :view view :before before :through through}))
      "A" (when-let [[epoch view primary state before through] (uints 6 fields)]
            (when (< before through)
              {:kind :advance :epoch epoch :view view :primary primary :state state
               :before before :through through}))
      ("Q" "X" "R")
      (let [[message epoch view from to & id] fields
            [epoch view from to :as envelope] (uints 4 [epoch view from to])]
        (when (and (#{"call" "vote" "new"} message) envelope
                   (some #{from} nodes) (some #{to} nodes) (not= from to)
                   (= node (if (= kind "R") to from))
                   (= 10 (count id)) (identity-fields? id))
          {:kind ({"Q" :queue "X" :refused "R" :decode} kind) :message message
           :from from :to to :epoch epoch :view view :key (vec fields)}))
      nil)))

(defn- read-trace [run node]
  (let [file (io/file run (str "n" node) "progress.log")]
    (try
      (with-open [r (io/reader file)]
        (let [[label & fields] (tokens (.readLine r))
              [id start] (uints 2 fields)]
          (if-not (and (= "trace-v1" label) (= node id))
            {:status :bad-header}
            (loop [trace {:start start :last start :rows [] :dropped 0 :truncated 0}]
              (let [[label & fields] (tokens (.readLine r))]
                (case label
                  "turn"
                  (let [[lo hi n lost :as ns] (uints 4 fields)
                        {:keys [last rows dropped]} trace]
                    (if-not (and ns (<= last lo hi) (<= n 1024)
                                 (<= (+ (count rows) n) 262144) (or (pos? n) (pos? lost)))
                      (assoc trace :status :bad-turn)
                      (let [added (into [] (comp (map (fn [_] (trace-row node (.readLine r))))
                                                  (take-while some?)
                                                  (map-indexed
                                                    (fn [i row]
                                                      (assoc row :node node :lo lo :hi hi
                                                             :index (+ (count rows) i)))))
                                        (range n))
                            trace (assoc trace :rows (into rows added) :last hi
                                               :dropped (+ dropped lost))]
                        (if (= n (count added))
                          (recur trace)
                          (assoc trace :status :bad-row :truncated (- n (count added)))))))

                  "end"
                  (let [[end n lost :as ns] (uints 3 fields)]
                    (if (and ns (<= (:last trace) end) (= (count (:rows trace)) n)
                             (<= (:dropped trace) lost) (nil? (.readLine r)))
                      (assoc trace :status :complete :end end :dropped lost)
                      (assoc trace :status :bad-footer)))

                  (assoc trace :status (if label :bad-record :no-footer))))))))
      (catch java.io.FileNotFoundException _ {:status (if (.exists file) :unreadable :missing)})
      (catch java.io.IOException _ {:status :unreadable}))))

(defn- trace-coverage! [node trace origin]
  (let [{:keys [status start end last rows dropped truncated]} trace
        path (str "n" node "/progress.log")]
    (if start
      (printf "%s: records=%d dropped=%d truncated=%d %s %s\n"
              path (count rows) dropped truncated (name status)
              (if origin (str "history coverage " (interval origin start (or end last)))
                  (format "monotonic ns %d..%d" start (or end last))))
      (printf "%s: %s\n" path (name status)))))

(defn- observed-before? [a b]
  (or (< (:hi a) (:lo b))
      (and (= (:node a) (:node b)) (< (:index a) (:index b)))))

(defn- unaccounted-advance? [choices advances]
  ;; Neither a replay nor a learned commit supplies a timestamp for choice.
  ;; Flag any effective prefix that no choice could already have covered.
  (loop [cs (sort-by :lo choices), [a & as] (sort-by :hi advances), frontier 0]
    (when a
      (if (and (seq cs) (<= (:lo (first cs)) (:hi a)))
        (recur (rest cs) (cons a as) (max frontier (:through (first cs))))
        (or (> (:through a) frontier) (recur cs as frontier))))))

(defn- group-evidence [traces rows origin]
  (let [choices (filter #(= :choice (:kind %)) rows)
        advances (filter #(= :advance (:kind %)) rows)]
    (cond
      (nil? origin) {:unknown "no history clock calibration"}
      (not-every? #(and (= :complete (:status %)) (zero? (:dropped %))
                        (<= (:start %) origin)) traces) {:unknown "incomplete trace coverage"}
      (some #(pos? (:epoch %)) (concat choices advances)) {:unknown "not a fixed epoch-zero group"}
      (unaccounted-advance? choices advances) {:unknown "effective prefix lacks a recorded choice"}
      :else {:choices choices :advances advances :origin origin :limit (apply min (map :end traces))})))

(defn- window-progress [{:keys [choices origin limit unknown]} start stop]
  ;; Both windows start at a confirmed completion. A bridge ends at repair
  ;; invocation (exclusive); final heal is followed to the common trace end.
  ;; Only choices above the group's prior high-water mark can move it.
  (if unknown
    {:unknown unknown}
    (let [base (+ origin start)
          end (if stop (+ origin stop) limit)]
      (cond
        (and stop (> end limit)) {:unknown "common trace coverage ends before bridge repair"}
        (and (nil? stop) (<= limit base)) {:unknown "group coverage ends before post-heal observation"}
        :else
        (let [prior (reduce max 0 (map :through (filter #(< (:hi %) base) choices)))
              new-choices (filter #(> (:through %) prior) choices)
              in-window (filter #(and (> (:lo %) base) (if stop (< (:lo %) end) (<= (:lo %) end))) new-choices)
              certain (filter #(if stop (< (:hi %) end) (<= (:hi %) end)) in-window)
              through (reduce max prior (map :through certain))
              earliest-end (when (seq certain) (reduce min (map :hi certain)))
              overlap (when earliest-end (filter #(<= (:lo %) earliest-end) in-window))
              possible-first (remove (fn [candidate] (some #(observed-before? % candidate) overlap)) overlap)]
          (if (some #(<= (:lo %) base (:hi %)) new-choices)
            {:unknown (if stop "choice overlaps bridge start" "choice overlaps final heal")}
            {:prior prior :through through :base base :length (- end base)
             :end-uncertain? (some #(> (:through %) through) in-window)
             :first-by earliest-end :possible-first possible-first}))))))

(defn- report-after-heal! [group heal]
  (let [unknown! #(printf "first new group commit unknown: %s\n" %)
        {:keys [unknown prior base length possible-first first-by end-uncertain?]}
        (when heal (window-progress group heal nil))]
    (cond
      (nil? heal) (unknown! "no successful final heal completion")
      unknown (unknown! unknown)
      :else
      (do
        (printf "group frontier at heal: %d; common trace limit +%.6fs\n" prior (seconds length))
        (cond
          (and (not first-by) end-uncertain?) (unknown! "choice overlaps common trace limit")
          (not first-by) (printf "no new group commit observed through +%.6fs\n" (seconds length))
          (not= 1 (count possible-first))
          (printf "first new group commit identity ambiguous across %d choices at %s after heal\n"
                  (count possible-first) (interval base (apply min (map :lo possible-first)) first-by))
          :else
          (let [{:keys [node epoch view through lo hi]} (first possible-first)]
            (printf "first new group commit after final heal: n%d epoch=%d view=%d ops=%d..%d choice=%s\n"
                    node epoch view (inc prior) through (interval base lo hi))
            (doseq [node nodes]
              (if-let [a (first (filter #(and (= node (:node %)) (> (:through %) prior)) (:advances group)))]
                (printf "  n%d effective through %d (view %d) at %s\n"
                        node (:through a) (:view a) (interval base (:lo a) (:hi a)))
                (printf "  n%d no effective advance above %d observed\n" node prior)))))))))

(defn- report-bridges! [group bridges]
  (when-not (seq bridges) (println "bridge progress: no confirmed bridge windows"))
  (doseq [{:keys [start stop]} bridges
          :let [{:keys [unknown prior through end-uncertain?]} (window-progress group start stop)]]
    (printf "bridge %.3fs..%.3fs: " (seconds start) (seconds stop))
    (cond
      unknown (printf "group frontier unknown: %s\n" unknown)
      end-uncertain? (printf "group frontier %d -> unknown (at least %d; higher choice overlaps repair invocation)\n"
                             prior through)
      :else (printf "group frontier %d -> %d\n" prior through))))

(defn- report-local-progress! [rows origin heal]
  (when (and origin heal)
    (let [base (+ origin heal)
          after (group-by (juxt :node :kind) (filter #(> (:lo %) base) rows))]
      (println "post-heal local commits (observed counts and highest prefix):")
      (doseq [node nodes]
        (printf "  n%d" node)
        (doseq [kind [:choice :advance]]
          (let [events (get after [node kind])]
            (printf " %s=%d" (name kind) (count events))
            (when (seq events)
              (let [peak (apply max-key :through events)]
                (printf " through=%d view=%d at %s" (:through peak) (:view peak)
                        (interval base (:lo peak) (:hi peak)))))))
        (println)))))

(defn- report-delivery! [rows origin heal]
  (when (and origin heal)
    (let [base (+ origin heal)
          messages (filter :message rows)
          queued (reduce (fn [m {:keys [key lo]}] (update m key #(min (or % lo) lo)))
                         {} (filter #(= :queue (:kind %)) messages))
          after (filter #(> (:lo %) base) messages)]
      (printf "view delivery after final heal (observed only; %d records overlap heal):\n"
              (count (filter #(<= (:lo %) base (:hi %)) messages)))
      (when-not (seq after) (println "  no post-heal view-message records"))
      (doseq [[[from to message] events] (sort-by key (group-by (juxt :from :to :message) after))]
        (let [counts (frequencies (map :kind events))
              decoded (filter #(= :decode (:kind %)) events)
              matched (filter #(when-let [q (get queued (:key %))] (<= q (:hi %))) decoded)]
          (printf "  n%d->n%d %s: queued=%d refused=%d decoded=%d matching-queue=%d"
                  from to message (counts :queue 0) (counts :refused 0) (counts :decode 0) (count matched))
          (doseq [[tag es] [["queue" (filter #(= :queue (:kind %)) events)] ["decode" decoded]]
                  :when (seq es)
                  :let [[a b] ((juxt first last) (sort-by :lo es))]]
            (printf " %s view %d at %s to view %d at %s"
                    tag (:view a) (interval base (:lo a) (:hi a))
                    (:view b) (interval base (:lo b) (:hi b))))
          (println))))))

(defn- tcp-row [line]
  (when-let [[_ recvq sendq local ln lp remote rn rp]
             (re-find #"^(?:\S+\s+)?(\d+)\s+(\d+)\s+(10\.77\.0\.([123]):(\d+))\s+(10\.77\.0\.([123]):(\d+))(?:\s|$)" line)]
    (when (and (not= ln rn) (or (= "7000" lp) (= "7000" rp)))
      (let [info (into {} (map (fn [[_ k v]] [k v]))
                       (re-seq #"(?:^|\s)(sk|ino|rto|backoff|unacked|lastrcv|bytes_received|segs_in):([\da-fA-F]+)(?=\s|$)" line))]
        {:endpoints [local remote] :local (parse-long ln) :remote (parse-long rn)
         :side (if (= "7000" lp) "accepted" "dialed")
         :cookie (if-let [sk (info "sk")] (str "sk:" sk) (some->> (info "ino") (str "ino:")))
         :info info :recvq recvq :sendq sendq
         :timer (second (re-find #"\btimer:\(([^)]+)\)" line))}))))

(defn- read-sockets [r node]
  (let [result (reduce
                 (fn [{:keys [pending] :as s} line]
                   (if-let [[_ start] (re-matches #"--- sample begin epoch-ms=(\d+) ---" line)]
                     (cond-> (assoc s :pending {:begin (parse-long start) :rows []})
                       pending (update :gaps inc))
                     (if-let [[_ end status] (re-matches #"--- sample end epoch-ms=(\d+) status=(\S+) ---" line)]
                       (let [end (parse-long end)
                             s (dissoc s :pending)]
                         (cond
                           (not (and (:begin pending) end (<= (:begin pending) end))) (update s :gaps inc)
                           (not= "ok" status) (update s :failed inc)
                           :else (-> s
                                     (update :ok inc)
                                     (update :unread + (count (remove some? (:rows pending))))
                                     (update :samples conj (assoc pending :end end)))))
                       (cond
                         (= line "--- sampler stopped ---") (assoc s :stopped (= nil pending))
                         (str/blank? line) s
                         pending (let [row (tcp-row line)]
                                   (update-in s [:pending :rows] conj (when (= node (:local row)) row)))
                         :else (update s :gaps inc)))))
                 {:ok 0 :failed 0 :gaps 0 :unread 0 :samples []} (line-seq r))]
    (cond-> result (:pending result) (update :gaps inc))))

(defn- socket-bounds [{:keys [begin end]} [offset-lo offset-hi]]
  [(+ (* begin ns-per-ms) offset-lo) (+ (* (inc end) ns-per-ms) offset-hi)])

(defn- retrans-timer? [row] (str/starts-with? (or (:timer row) "") "on,"))

(defn- socket-rows! [samples heal wall]
  (let [rank #(or (parse-long (get (:info %) "backoff" "")) -1)
        rows (for [sample samples
                   :let [[lo hi] (when (and wall heal) (socket-bounds sample wall))]
                   :when (or (nil? lo) (> lo heal))
                   row (:rows sample) :when row]
               (assoc row :lo lo :hi hi :sample (:begin sample)))]
    (doseq [[[node peer side] es] (sort-by key (group-by (juxt :local :remote :side) rows))
            :let [sockets (vals (group-by (juxt :endpoints #(or (:cookie %) (:sample %))) es))
                  active (filter #(some retrans-timer? %) sockets)
                  peak (when (seq active)
                         (apply max-key #(apply max (map rank (filter retrans-timer? %))) active))
                  latest (apply max-key #(:sample (last %)) sockets)
                  shown (distinct (remove nil? [peak latest]))]]
      (printf "  n%d->n%d %s: %d socket identities (peak on-timer and latest, if observed)\n"
              node peer side (count sockets))
      (doseq [rs shown]
        (let [a (first rs), b (last rs)
              [local remote] (:endpoints a)
              counters (fn [k] (str (get (:info a) k "?") "->" (get (:info b) k "?")))
              timestamp #(if (:lo %) (interval heal (:lo %) (:hi %)) "unaligned")
              peak (last (sort-by rank (filter retrans-timer? rs)))]
          (printf "    %s %s %s samples=%d %s to %s bytes_received:%s lastrcv:%sms segs_in:%s\n"
                  local remote (or (:cookie a) "id=?") (count rs) (timestamp a) (timestamp b)
                  (counters "bytes_received") (counters "lastrcv") (counters "segs_in"))
          (when peak
            (printf "      timer=%s backoff=%s unacked=%s rto=%s recv-q=%s send-q=%s at %s\n"
                    (:timer peak) (get (:info peak) "backoff" "?") (get (:info peak) "unacked" "?")
                    (get (:info peak) "rto" "?") (:recvq peak) (:sendq peak) (timestamp peak))))))))

(defn- socket-report! [run node wall heal]
  (let [path (str "n" node "/peer-sockets.log")
        file (io/file run path)]
    (try
      (with-open [r (io/reader file)]
        (let [{:keys [ok failed gaps stopped unread samples]} (read-sockets r node)]
          (printf "%s: ok=%d failed=%d gaps=%d stopped=%s unread-rows=%d empty-ok=%d\n"
                  path ok failed gaps (if stopped "yes" "no") unread
                  (count (filter #(empty? (:rows %)) samples)))
          (when (and wall heal)
            (let [bounds (map #(socket-bounds % wall) samples)]
              (printf "  successful samples after heal=%d overlapping heal=%d latest=%s\n"
                      (count (filter (fn [[lo _]] (> lo heal)) bounds))
                      (count (filter (fn [[lo hi]] (<= lo heal hi)) bounds))
                      (if-let [[lo hi] (last bounds)] (interval heal lo hi) "none"))))
          (socket-rows! samples heal wall)))
      (catch java.io.FileNotFoundException _ (printf "%s: %s\n" path (if (.exists file) "unreadable" "missing")))
      (catch Exception _ (printf "%s: unreadable or malformed\n" path)))))

(defn report! [run {:keys [heal bridges]}]
  (let [{:keys [origin wall why]} (calibration run)
        traces (mapv #(read-trace run %) nodes)
        rows (mapcat :rows traces)
        phases (frequencies (map :kind rows))
        group (group-evidence traces rows origin)]
    (if origin
      (println "progress clock: shared Linux monotonic ns; observation intervals are whole turns")
      (println "progress clock: history origin unavailable"))
    (when heal (printf "final network heal completion: %.9fs (history)\n" (seconds heal)))
    (doseq [[node trace] (map vector nodes traces)] (trace-coverage! node trace origin))
    (printf "commit observations: quorum choices=%d effective advances=%d\n" (phases :choice 0) (phases :advance 0))
    (report-after-heal! group heal)
    (report-bridges! group bridges)
    (report-local-progress! rows origin heal)
    (report-delivery! rows origin heal)
    (println (if (and wall heal)
               "socket time: ms brackets aligned assuming no intervening wall-clock step"
               (str "socket time: unaligned (" (cond (nil? origin) "clock missing" (nil? heal) "heal missing" :else why) ")")))
    (doseq [node nodes] (socket-report! run node wall heal))))
