(ns vsr.kv.checker
  "What makes a run valid, including recovery after injected faults."
  (:require [clojure.set :as set]
            [clojure.string :as str]
            [jepsen [checker :as checker]
                    [generator :as gen]
                    [history :as h]
                    [store :as store]]
            [jepsen.tests.cycle.append :as append]
            [vsr.kv.db :as db]
            [vsr.kv.kill :as kill])
  (:import (java.io File)))

(defn- outcomes
  "Always count whole-run successes, and tolerate :info and :fail only with faults."
  [min-ok faults?]
  (reify checker/Checker
    (check [_ _ history _]
      (let [{:keys [ok fail info] :or {ok 0, fail 0, info 0}}
            (frequencies (map :type (h/client-ops history)))]
        {:valid? (and (<= min-ok ok) (or faults? (and (zero? fail) (zero? info))))
         :ok     ok
         :fail   fail
         :info   info
         :min-ok min-ok}))))

(defn- reports
  "The lines of the logs in the run's directory with which a sanitizer begins
  to report."
  [test]
  (let [run (store/path test)]
    (for [^File f (sort (file-seq run))
          :when (and (.isFile f)
                     (re-matches #"server\.log|\d+\.log" (.getName f)))
          line (str/split-lines (slurp f))
          :when (re-find #"Sanitizer|runtime error" line)]
      {:log  (str (.relativize (.toPath run) (.toPath f)))
       :line line})))

(def ^:private servers
  "Every server ran until its SIGTERM and then exited 0, and no sanitizer
  reported anything, in a server or in a client."
  (reify checker/Checker
    (check [_ test _ _]
      (let [ends (into (sorted-map)
                       (for [node (:nodes test)]
                         [node {:status (db/exit-status test node)
                                :early? (db/ended-early? test node)}]))
            reports (reports test)]
        {:valid?  (and (every? #(= {:status 0, :early? false} %) (vals ends))
                       (empty? reports))
         :servers ends
         :reports reports}))))

(def final-repairs
  "The combined packages' repair functions and their aliases in final cleanup."
  {:partition [:stop-partition :final-stop-partition]
   :pause     [:resume :final-resume]
   :kill      [:restart-all :final-start]})

(def ^:private restart-kinds #{:kept :empty})
(def ^:private roles #{:primary :backup :unknown})
(def ^:private crash-fs #{:kill-one :restart-one :final-start})
(def ^:private attempt-key (juxt :node :id))

(defn- start-result? [nodes value]
  (and (map? value) (contains? nodes (:node value)) (pos-int? (:id value))
       (contains? restart-kinds (:kind value))))

(defn- final-start-result? [nodes value]
  (let [starts (:starts value)]
    (and (= :all-started (:result value))
         (vector? starts) (<= (count starts) 1)
         (every? #(start-result? nodes %) starts))))

(defn- crash-invocation? [op]
  (and (crash-fs (:f op)) (= :info (:type op)) (nil? (:value op)) (not (:error op))))

(defn- crash-pair? [before after]
  (and (crash-invocation? before) (= (:f before) (:f after))
       (not (crash-invocation? after))
       (nat-int? (:time before)) (nat-int? (:time after))
       (<= (:time before) (:time after))))

(defn- crash-ops
  "The sole nemesis is serial. Pair adjacent nemesis records, not arbitrary
  later results with the same :f. Client events may intervene."
  [history]
  (for [[before op after] (partition 3 1 (concat [nil] (filter #(= :nemesis (:process %)) history) [nil]))
        :when (crash-fs (:f op))]
    (if (crash-invocation? op)
      {:invocation op, :paired? (crash-pair? op after)}
      {:result op, :begin (when (crash-pair? before op) (:time before))})))

(defn- within? [begin time end]
  (and (nat-int? begin) (nat-int? time) (nat-int? end) (<= begin time end)))

(defn- fault-result? [nodes begin {:keys [f type time value error]}]
  (and (some? begin) (= :info type) (not error)
       (case f
         :kill-one (and (contains? nodes (:node value))
                        (case (:result value)
                          :killed (and (nat-int? (:id value)) (roles (:role value))
                                       (within? begin (:at value) time))
                          :refused (keyword? (:reason value))
                          false))
         :restart-one (case (:result value)
                        :started (start-result? nodes value)
                        :noop (= :none-down (:reason value))
                        false)
         :final-start (final-start-result? nodes value)
         false)))

(defn- load-ledger [test node]
  (try
    {:attempts (mapv #(assoc % :node node) (db/starts test node))}
    (catch Exception e
      {:attempts [], :error {:node node, :reason :unreadable-ledger, :message (.getMessage e)}})))

(defn- readable-log? [{:keys [^File log]}]
  (and log (.isFile log) (.canRead log)))

(defn- memlock-retry? [{:keys [end status diagnostic log launched? normal at] :as attempt}]
  (and (= :memlock-retry end) (= 1 status) (not launched?) (nil? normal) (nil? at)
       (restart-kinds (:kind attempt)) (readable-log? attempt)
       (let [text (slurp log)]
         (and (not (re-find #"(?m)^kv \d+: started over " text))
              (string? diagnostic) (= diagnostic (kill/memlock-diagnostic text))))))

(defn- shown-start? [{:keys [id kind started launched?]}]
  (and (true? launched?)
       (if (= 0 id)
         (and (= :new kind) (or (nil? started) (nat-int? started)))
         (and (pos-int? id) (restart-kinds kind) (nat-int? started)))))

(defn- signal-exit? [{:keys [end status at started] :as attempt}]
  (and (shown-start? attempt) (= :kill end) (= 137 status) (nat-int? at)
       (<= (or started 0) at)))

(defn- term-exit? [{:keys [end status at] :as attempt}]
  (and (shown-start? attempt) (= :term end) (= 0 status) (nil? at)))

(defn- observed-normal [{:keys [started normal end at]}]
  (when (map? normal)
    (let [{:keys [time committed]} normal]
      (when (and (nat-int? started) (nat-int? time) (nat-int? committed)
                 (<= started time) (or (not= :kill end) (and (nat-int? at) (<= time at))))
        (select-keys normal [:time :committed])))))

(defn- sole [xs]
  (when (= 1 (count xs)) (first xs)))

(defn- live-at? [{:keys [started at] :as attempt} time]
  ;; Clean TERM is teardown, after the nemesis has stopped. An unexplained
  ;; exit has no such bound, and a failed launch never supplies a live peer.
  (and (or (term-exit? attempt) (and (signal-exit? attempt) (< time at)))
       (<= (or started 0) time)))

(defn- live-at [attempts time]
  (sole (filter #(live-at? % time) attempts)))

(defn- eligible-at? [attempts time]
  (when-let [attempt (live-at attempts time)]
    (or (= :new (:kind attempt))
        (when-let [normal (observed-normal attempt)] (<= (:time normal) time)))))

(defn- down-at? [attempts time kills]
  (let [latest (last (filter #(and (shown-start? %) (<= (or (:started %) 0) time)) attempts))]
    (and (contains? kills (attempt-key latest)) (<= (:at latest) time))))

(defn- ledger-errors
  "Every attempt has its own files and a permitted end, in one contiguous
  sequence. Only a killed attempt (or a failed retry) can have a successor."
  [node attempts]
  (let [last-id (dec (count attempts))]
    (if (neg? last-id)
      [{:node node, :reason :missing-ledger}]
      (vec
        (mapcat (fn [[i {:keys [id started kind end] :as attempt}]]
                  (let [previous (get attempts (dec i))
                        next (get attempts (inc i))
                        after (case (:end previous)
                                :kill (:at previous)
                                :memlock-retry (:started previous)
                                nil)
                        issue #(hash-map :node node, :id id, :reason %)]
                    (cond-> []
                      (not= id i) (conj (issue :noncontiguous-attempts))
                      (not (readable-log? attempt)) (conj (issue :missing-log))
                      (and (pos? i) (not (and (nat-int? after) (nat-int? started) (< after started))))
                      (conj (issue :invalid-launch-order))
                      (not (cond
                             (= i last-id) (term-exit? attempt)
                             (= :memlock-retry end) (and (pos? i) (= kind (:kind next))
                                                         (:retry? attempt))
                             :else (signal-exit? attempt)))
                      (conj (issue :unexpected-end)))))
                (map-indexed vector attempts))))))

(defn- launch-claims [{:keys [value f]}]
  (case f
    :restart-one (when (= :started (:result value)) [value])
    :final-start (when (vector? (:starts value)) (filter map? (:starts value)))
    nil))

(defn- launch-matches? [attempts {:keys [value begin time]} {:keys [id kind started] :as attempt}]
  (and (shown-start? attempt) (= (:kind value) kind) (within? begin started time)
       ;; A documented failed attempt is an allowed retry of this launch,
       ;; not another operation before the recorded restart invocation.
       (every? #(within? begin (:started %) started)
               (->> attempts (take-while #(< (:id %) id)) reverse (take-while :retry?)))))

(defn- corroborated
  "Join the history to the attempt files, requiring a unique, valid claim
  and attempt for the same node and generation."
  [claims records matches?]
  (into #{}
        (keep (fn [[key claims]]
                (let [claim (sole claims)
                      attempt (sole (get records key))]
                  (when (and (:valid? claim) attempt (matches? claim attempt)) key))))
        claims))

(defn- next-launch
  "Advance only across consecutive, corroborated failed retries. An unknown
  generation might have launched, so do not attach a later start to this kill."
  [records [node id] at]
  (when (and (nat-int? id) (nat-int? at))
    (loop [id (inc id), after at, kind nil]
      (when-let [attempt (sole (get records [node id]))]
        (let [{:keys [started retry? launched?] attempt-kind :kind} attempt
              timed? (and (nat-int? started) (< after started))]
          (when (and (restart-kinds attempt-kind) (or (nil? kind) (= kind attempt-kind)))
            (cond
              (and retry? timed?) (recur (inc id) started attempt-kind)
              (true? launched?)   (if timed? attempt (dissoc attempt :started :normal)))))))))

(defn- kill-event [records claims [node id :as key]]
  (let [attempt (sole (get records key))
        claim (:value (sole (get claims key)))
        at (or (when (and (= :kill (:end attempt)) (nat-int? (:at attempt))) (:at attempt))
               (when (nat-int? (:at claim)) (:at claim)))
        role (when (and (= at (:at claim)) (roles (:role claim))) (:role claim))
        next (next-launch records key at)]
    {:node node, :id id, :at at, :role (or role :unknown)
     :kind (:kind next), :started (:started next), :normal (observed-normal next)}))

(defn- crash-checks [test history faults]
  (let [nodes (set (:nodes test))
        ledgers (mapv #(load-ledger test %) (:nodes test))
        by-node (into {} (map (fn [node {:keys [attempts]}]
                                [node (mapv #(assoc % :retry? (memlock-retry? %)) attempts)])
                              (:nodes test) ledgers))
        attempts (mapcat val by-node)
        records (group-by attempt-key attempts)
        ops (crash-ops history)
        results (into [] (keep (fn [{:keys [result begin]}]
                                 (when result
                                   (assoc result :begin begin, :valid? (fault-result? nodes begin result))))) ops)
        kill-claims (group-by (comp attempt-key :value)
                              (filter #(and (= :kill-one (:f %)) (= :killed (get-in % [:value :result]))
                                            (= :info (:type %)) (not (:error %))) results))
        start-claims (group-by (comp attempt-key :value)
                               (for [op results, start (launch-claims op)] (assoc op :value start)))
        kills (corroborated kill-claims records
                            (fn [{:keys [value]} attempt]
                              (and (signal-exit? attempt) (= (:at value) (:at attempt)))))
        launches (corroborated start-claims records
                               (fn [claim attempt]
                                 (launch-matches? (get by-node (:node attempt)) claim attempt)))
        recorded-signals (filter #(= :kill (:end %)) attempts)
        kill-keys (into (set (keys kill-claims)) (map attempt-key) recorded-signals)
        recorded-times (into #{} (keep :at) recorded-signals)
        ;; At one signal time the serial controller can only have sent one
        ;; kill. Keep unmatched claims as errors, not duplicate episodes.
        event-keys (into (into #{} (map attempt-key) recorded-signals)
                         (keep (fn [[key claims]]
                                 (when-not (some #(contains? recorded-times (get-in % [:value :at])) claims)
                                   key))) kill-claims)
        start-keys (into (set (keys start-claims)) (map attempt-key)
                         (filter #(and (pos-int? (:id %)) (true? (:launched? %))) attempts))
        unmatched-kills (set/difference kill-keys kills)
        unmatched-starts (set/difference start-keys launches)
        events (->> event-keys (map #(kill-event records kill-claims %))
                    (sort-by (juxt #(or (:at %) Long/MAX_VALUE) (comp pr-str attempt-key))) vec)
        process-errors (into (vec (keep :error ledgers))
                             (mapcat (fn [[node attempts]] (ledger-errors node attempts))) by-node)
        ledger-gaps (filterv #(#{:unreadable-ledger :missing-ledger :noncontiguous-attempts
                                 :invalid-launch-order} (:reason %)) process-errors)
        aside (vec (for [{:keys [node id aside]} attempts
                         :when (not (and (coll? aside) (empty? aside)))]
                     {:node node, :id id, :aside aside}))
        ineligible (vec (for [{:keys [node at] :as event} events
                              :when (contains? kills (attempt-key event))
                              :let [peers (filterv #(not (eligible-at? (get by-node %) at))
                                                   (remove #{node} (:nodes test)))]
                              :when (seq peers)]
                          (assoc (select-keys event [:node :id :at]) :peers peers)))
        bad-ops (into (vec (keep (fn [{:keys [invocation paired?]}]
                                  (when (and invocation (not paired?))
                                    (assoc (select-keys invocation [:f :time]) :reason :missing-result))) ops))
                      (keep (fn [{:keys [f time value valid?] :as op}]
                              (cond
                                (not valid?) (assoc (select-keys op [:f :time :value :error]) :reason :invalid-result)
                                (and (#{:noop :all-started} (:result value))
                                     (some #(not (live-at (get by-node %) time)) nodes))
                                {:f f, :time time, :reason :node-not-running}))) results)
        bad-resumes (for [{:keys [f time value process type error]} history
                          :when (and (= [:nemesis :info :final-resume] [process type f])
                                     (not error) (nat-int? time) (map? value))
                          :let [not-down (filterv #(and (= :down (get value %))
                                                        (not (down-at? (get by-node %) time kills)))
                                                  (:nodes test))]
                          :when (seq not-down)]
                      {:f f, :time time, :not-down not-down})
        load-end (:time (last (h/client-ops history)))
        missing-normal (vec (for [[node id :as key] (sort-by pr-str (set/difference start-keys kills))
                                  :let [attempt (sole (get records key))
                                        normal (when (shown-start? attempt) (observed-normal attempt))]
                                  :when (not (and normal (nat-int? load-end) (< (:time normal) load-end)))]
                              (assoc (select-keys attempt [:kind :started :normal]) :node node :id id)))
        missing-coverage (when (= #{:kill} faults)
                           {:nodes (set/difference nodes (into #{} (map first) kills))
                            :kinds (set/difference restart-kinds
                                                  (into #{} (map #(:kind (sole (get records %)))) launches))})
        reports (vec (reports test))]
    {:servers {:valid? (and (= 3 (count by-node)) (empty? process-errors) (empty? unmatched-kills)
                            (empty? reports))
               :servers (into (sorted-map)
                              (map (fn [[node attempts]]
                                     [node (mapv #(select-keys % [:id :kind :status :end]) attempts)])) by-node)
               :errors process-errors, :unmatched-kills unmatched-kills, :reports reports}
     :rejoined {:valid? (and (nat-int? load-end) (empty? missing-normal))
                :load-end load-end, :missing-normal missing-normal}
     :kills {:valid? (and (= 3 (count by-node))
                          (every? empty? [unmatched-kills unmatched-starts ledger-gaps aside ineligible bad-ops bad-resumes])
                          (every? empty? (vals missing-coverage)))
             :events events, :unmatched-kills unmatched-kills, :unmatched-starts unmatched-starts
             :ineligible ineligible, :aside aside, :history-errors (into bad-ops bad-resumes)
             :ledger-gaps ledger-gaps, :missing-coverage missing-coverage}}))

(defn- repair-completion?
  "Jepsen's nemesis writes :info for both halves, including errors. Only the
  completion of a successful combined-package repair carries these results."
  [nodes kills? {:keys [process type f value time error]}]
  (and (= :nemesis process) (= :info type) (not error) (integer? time) (not (neg? time))
       (case f
         :final-stop-partition (= :network-healed value)
         :final-resume         (and (map? value) (= nodes (set (keys value)))
                                    (every? (if kills? #{:resumed :down} #{:resumed})
                                            (vals value)))
         :final-start          (final-start-result? nodes value)
         false)))

(defn- recovery
  "Check each invocation at or after the last final repair plus settling time."
  [{:keys [faults settle min-recovery-ok]}]
  (let [required (into #{} (map (comp second final-repairs)) faults)
        settle-nanos (gen/secs->nanos settle)]
    (reify checker/Checker
      (check [_ test history _]
        (let [kills? (contains? faults :kill)
              nodes (set (:nodes test))
              final-starts (when kills?
                             (into #{} (keep (fn [{:keys [result begin]}]
                                             (when (and begin (= :final-start (:f result))) result)))
                                   (crash-ops history)))
              repairs (into {} (comp (filter #(contains? required (:f %)))
                                     (filter #(or (not= :final-start (:f %))
                                                  (contains? final-starts %)))
                                     (filter #(repair-completion? nodes kills? %))
                                     (map (juxt :f identity)))
                            history)
              resume (:final-resume repairs)
              start (:final-start repairs)
              ; Nothing timed can run between final resume and start. A down
              ; no-op in resume counts only when the final start repairs it.
              resumed-down (into #{} (keep (fn [[node result]] (when (= :down result) node)))
                                 (:value resume))
              started (into #{} (map :node) (get-in start [:value :starts]))
              repairs (if (and resume start (not= resumed-down started))
                        (dissoc repairs :final-resume)
                        repairs)
              missing (set/difference required (set (keys repairs)))
              order (when kills? (filterv repairs [:final-stop-partition :final-resume :final-start]))]
          (cond
            (seq missing) {:valid? false, :missing-cleanup missing}
            (and kills? (not (apply <= 0 (map #(:time (repairs %)) order))))
            {:valid? false, :out-of-order order}
            :else
            (let [cutoff (+ (apply max (map :time (vals repairs))) settle-nanos)
                  clients (h/client-ops history)
                  counts (->> (h/invokes clients)
                              (filter #(<= cutoff (:time %)))
                              (map #(if-let [end (h/completion clients %)]
                                      (:type end)
                                      :incomplete))
                              frequencies)
                  ok (get counts :ok 0)]
              {:valid? (and (<= min-recovery-ok ok) (empty? (dissoc counts :ok)))
               :cutoff cutoff
               :ok ok
               :fail (get counts :fail 0)
               :info (get counts :info 0)
               :incomplete (get counts :incomplete 0)
               :min-recovery-ok min-recovery-ok})))))))

(defn- crash-part [result part]
  (reify checker/Checker
    (check [_ _ _ _] (part @result))))

(defn checker [{:keys [min-ok faults] :as options}]
  (let [faults? (boolean (seq faults))
        parts (cond-> {:elle     (append/checker {:consistency-models [:strict-serializable]})
                       :outcomes (outcomes min-ok faults?)
                       :servers  servers}
                faults? (assoc :recovery (recovery options)))]
    (if (contains? faults :kill)
      (reify checker/Checker
        (check [_ test history opts]
          (let [result (delay (crash-checks test history faults))
                parts (into parts (map (fn [part] [part (crash-part result part)]))
                            [:servers :rejoined :kills])]
            (checker/check (checker/compose parts) test history opts))))
      (checker/compose parts))))
