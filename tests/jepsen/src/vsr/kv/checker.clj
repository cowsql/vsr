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
            [vsr.kv.kill :as kill]
            [vsr.kv.nodes :as nodes])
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
(def ^:private crash-fs #{:kill-one :kill-group :restart-one :final-start})
(def ^:private attempt-key (juxt :node :id))

(defn- start-result? [nodes value]
  (and (map? value) (contains? nodes (:node value)) (pos-int? (:id value))
       (contains? restart-kinds (:kind value))))

(defn- final-start-result? [nodes durable? value]
  (let [starts (:starts value)]
    (and (= :all-started (:result value))
         (vector? starts) (or durable? (<= (count starts) 1))
         (every? #(start-result? nodes %) starts)
         (= (count starts) (count (into #{} (map :node) starts))))))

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

(defn- kill-result? [nodes begin time {:keys [node id at role] :as value}]
  (and (map? value) (contains? nodes node) (nat-int? id) (roles role)
       (within? begin at time)))

(defn- fault-result? [nodes durable? begin {:keys [f type time value error]}]
  (and (some? begin) (= :info type) (not error)
       (case f
         :kill-one (case (:result value)
                     :killed (kill-result? nodes begin time value)
                     :refused (and (contains? nodes (:node value)) (keyword? (:reason value)))
                     false)
         :kill-group (case (:result value)
                       :killed-group (let [kills (:kills value)]
                                       (and (vector? kills) (<= 2 (count kills) 3)
                                            (every? #(kill-result? nodes begin time %) kills)
                                            (apply distinct? (map :node kills))))
                       :refused (= :not-enough-live (:reason value))
                       false)
         :restart-one (case (:result value)
                        :started (start-result? nodes value)
                        :noop (= :none-down (:reason value))
                        false)
         :final-start (final-start-result? nodes durable? value)
         false)))

(defn- load-ledger [test node]
  (try
    {:attempts (mapv #(assoc % :node node) (db/starts test node))}
    (catch Exception e
      {:attempts [], :error {:node node, :reason :unreadable-ledger, :message (.getMessage e)}})))

(defn- readable-log? [{:keys [^File log]}]
  (and log (.isFile log) (.canRead log)))

(defn- status-path
  "Ordered, complete status lines from this process, not its peers or retries.
   The log can show NORMAL even when the controller did not observe it in time."
  [{:keys [node log] :as attempt}]
  (when (readable-log? attempt)
    (let [replica (nodes/replica-id node)]
      (reduce (fn [path [_ id state committed]]
                (if (= replica (parse-long id))
                  (case state
                    "recovering" (assoc path :recovering? true)
                    "normal" (if (contains? path :normal-committed)
                               path
                               (assoc path :normal-committed (parse-long committed)
                                           :recovering-before-normal? (:recovering? path))))
                  path))
              {}
              (re-seq #"(?m)^kv (\d+): (normal|recovering), view \d+, primary \d+, committed (\d+)\n"
                      (slurp log))))))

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

(defn- observed-normal [{:keys [id started normal end at]}]
  (when (map? normal)
    (let [{:keys [time committed]} normal
          start (or started (when (= 0 id) 0))]
      (when (and (nat-int? start) (nat-int? time) (nat-int? committed)
                 (<= start time) (or (not= :kill end) (and (nat-int? at) (<= time at))))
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

(defn- eligible-at? [attempts time durable?]
  (when-let [attempt (live-at attempts time)]
    (or (and (not durable?) (= :new (:kind attempt)))
        (when-let [{:keys [committed] observed-at :time} (observed-normal attempt)]
          (and (<= observed-at time)
               (or (not durable?) (= committed (get-in attempt [:path :normal-committed]))))))))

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

(defn- signal-claims [{:keys [f type value error]}]
  (when (and (= :info type) (not error))
    (case f
      :kill-one (when (= :killed (:result value)) [value])
      :kill-group (when (and (= :killed-group (:result value)) (vector? (:kills value)))
                    (filter map? (:kills value)))
      nil)))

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
  "The next corroborated launch and its trusted, consecutive failed retries.
   Do not step across an unknown generation to attach a later start."
  [records launches [node id] at]
  (when (and (nat-int? id) (nat-int? at))
    (loop [id (inc id), after at, retries []]
      (when-let [{:keys [kind started retry?] :as attempt} (sole (get records [node id]))]
        (when (and (restart-kinds kind) (nat-int? started) (< after started)
                   (or (empty? retries) (= kind (:kind (peek retries)))))
          (cond
            retry? (recur (inc id) started (conj retries attempt))
            (contains? launches [node id]) (conj retries attempt)))))))

(defn- kill-event [records claims returns [node id :as key]]
  (let [attempt (sole (get records key))
        claim (:value (sole (get claims key)))
        at (or (when (and (= :kill (:end attempt)) (nat-int? (:at attempt))) (:at attempt))
               (when (nat-int? (:at claim)) (:at claim)))
        role (when (and (= at (:at claim)) (roles (:role claim))) (:role claim))
        next (peek (get returns key))]
    {:node node, :id id, :at at, :role (or role :unknown)
     :kind (:kind next), :started (:started next), :normal (observed-normal next)}))

(defn- confirmed-group?
  "The group result is the exit-confirmation barrier, not the last signal.
   Even a failed replacement attempt must start after that barrier."
  [by-node records kills {:keys [value time]}]
  (let [claims (:kills value)
        first-signal (apply min (map :at claims))]
    (every? (fn [{:keys [node id] :as claim}]
              (let [key (attempt-key claim)
                    attempt (sole (get records key))]
                (and (contains? kills key) (<= (or (:started attempt) 0) first-signal)
                     (every? #(within? time (:started %) Long/MAX_VALUE)
                             (filter #(< id (:id %)) (get by-node node))))))
            claims)))

(defn- ineligible-peers [by-node members node at durable?]
  (filterv #(not (eligible-at? (get by-node %) at durable?)) (remove #{node} members)))

(defn- wipe-error [by-node members kill-at begin chain]
  (let [{:keys [node started emptied-at]} (first chain)
        error #(hash-map :reason %, :emptied-at emptied-at)]
    (cond
      (not (and (within? begin emptied-at started) (< kill-at emptied-at)
                (not-any? (comp some? :emptied-at) (rest chain))))
      (error :invalid-wipe-time)

      :else (let [peers (ineligible-peers by-node members node emptied-at true)]
              (when (seq peers) (assoc (error :ineligible-at-wipe) :peers peers))))))

(defn- return-errors [by-node members records kills returns start-claims whole-groups durable?]
  (let [whole-kills (into #{} cat whole-groups)]
    (into []
          (mapcat (fn [[key chain]]
                    (let [{old-path :path kill-at :at} (sole (get records key))
                          {:keys [node id kind path] :as launch} (peek chain)
                          empty? (= :empty kind)
                          begin (:begin (sole (get start-claims (attempt-key launch))))
                          issue #(hash-map :node node, :id id, :reason %)]
                      (cond-> []
                        (and empty? (contains? whole-kills key))
                        (conj (issue :emptied-whole-group-return))

                        (and empty? (or (contains? path :normal-committed) (observed-normal launch))
                             (not (:recovering-before-normal? path)))
                        (conj (issue :empty-skipped-recovering))

                        (and durable? (= :kept kind) (contains? old-path :normal-committed) (:recovering? path))
                        (conj (issue :kept-recovering-after-normal))

                        (and durable? empty?)
                        (into (when-let [error (wipe-error by-node members kill-at begin chain)]
                                [(merge (select-keys launch [:node :id]) error)]))))))
          (select-keys returns kills))))

(defn- down-nodes-at [by-node time kills starting]
  (into #{}
        (keep (fn [[node attempts]]
                (when (down-at? (remove #(and (= time (:started %)) (starting (attempt-key %))) attempts)
                                time kills)
                  node)))
        by-node))

(defn- operation-error [by-node kills durable? {:keys [f begin time value valid?] :as op}]
  (cond
    (or (not valid?) (and (= :kill-group f) (not durable?)))
    (assoc (select-keys op [:f :time :value :error]) :reason :invalid-result)

    (and (#{:noop :all-started} (:result value)) (some #(not (live-at % time)) (vals by-node)))
    {:f f, :time time, :reason :node-not-running}

    (= :final-start f)
    (let [starts (:starts value)
          down (down-nodes-at by-node begin kills (into #{} (map attempt-key) starts))]
      (when (not= down (into #{} (map :node) starts))
        {:f f, :time time, :reason :starts-do-not-match-down, :down down}))))

(defn- resume-errors [by-node kills history]
  (for [{:keys [f time value process type error]} history
        :when (and (= [:nemesis :info :final-resume] [process type f])
                   (not error) (nat-int? time) (map? value))
        :let [down (down-nodes-at by-node time kills #{})
              claimed (into #{} (keep (fn [[node result]] (when (= :down result) node))) value)
              not-down (sort-by pr-str (set/difference claimed down))
              missing-down (sort-by pr-str (set/difference down claimed))]
        :when (not= claimed down)]
    (cond-> {:f f, :time time}
      (seq not-down) (assoc :not-down (vec not-down))
      (seq missing-down) (assoc :missing-down (vec missing-down)))))

(defn- crash-checks [test history faults]
  (let [{:keys [nodes durability] :or {durability :replicated}} test
        members nodes
        nodes (set members)
        durable? (= :durable durability)
        ledgers (mapv #(load-ledger test %) members)
        by-node (into {} (map (fn [node {:keys [attempts]}]
                                [node (mapv #(assoc % :retry? (memlock-retry? %) :path (status-path %)) attempts)])
                              members ledgers))
        attempts (mapcat val by-node)
        records (group-by attempt-key attempts)
        ops (crash-ops history)
        results (into [] (keep (fn [{:keys [result begin]}]
                                 (when result
                                   (assoc result :begin begin, :valid? (fault-result? nodes durable? begin result))))) ops)
        kill-claims (group-by (comp attempt-key :value)
                              (for [op results, signal (signal-claims op)] (assoc op :value signal)))
        start-claims (group-by (comp attempt-key :value)
                               (for [op results, start (launch-claims op)] (assoc op :value start)))
        kills (corroborated kill-claims records
                            (fn [{:keys [value]} attempt]
                              (and (signal-exit? attempt) (= (:at value) (:at attempt)))))
        launches (corroborated start-claims records
                               (fn [claim attempt]
                                 (launch-matches? (get by-node (:node attempt)) claim attempt)))
        recorded-signals (filter #(= :kill (:end %)) attempts)
        returns (into {} (keep (fn [{:keys [at] :as signal}]
                                 (let [key (attempt-key signal)]
                                   (when-let [chain (next-launch records launches key at)] [key chain]))))
                      recorded-signals)
        group-results (when durable?
                        (filter #(and (:valid? %) (= :killed-group (get-in % [:value :result]))) results))
        {groups true, unconfirmed-groups false} (group-by #(confirmed-group? by-node records kills %) group-results)
        whole-groups (into []
                           (keep (fn [op]
                                   (let [keys (mapv attempt-key (get-in op [:value :kills]))]
                                     (when (and (= 3 (count keys)) (= nodes (set (map first keys)))) keys))))
                           groups)
        kill-keys (into (set (keys kill-claims)) (map attempt-key) recorded-signals)
        recorded-times (into #{} (keep :at) recorded-signals)
        ;; A history-only claim at a recorded signal's time cannot establish
        ;; another event. Keep the unmatched claim in the errors instead.
        event-keys (into (into #{} (map attempt-key) recorded-signals)
                         (keep (fn [[key claims]]
                                 (when-not (some #(contains? recorded-times (get-in % [:value :at])) claims)
                                   key))) kill-claims)
        start-keys (into (set (keys start-claims)) (map attempt-key)
                         (filter #(and (pos-int? (:id %)) (true? (:launched? %))) attempts))
        unmatched-kills (set/difference kill-keys kills)
        unmatched-starts (set/difference start-keys launches)
        events (->> event-keys (map #(kill-event records kill-claims returns %))
                    (sort-by (juxt #(or (:at %) Long/MAX_VALUE) (comp pr-str attempt-key))) vec)
        process-errors (into (vec (keep :error ledgers))
                             (mapcat (fn [[node attempts]] (ledger-errors node attempts))) by-node)
        ledger-gaps (filterv #(#{:unreadable-ledger :missing-ledger :noncontiguous-attempts
                                 :invalid-launch-order :missing-log} (:reason %)) process-errors)
        aside (vec (for [{:keys [node id aside]} attempts
                         :when (not (and (coll? aside) (empty? aside)))]
                     {:node node, :id id, :aside aside}))
        ineligible (when-not durable?
                     (vec (for [{:keys [node at] :as event} events
                                :when (contains? kills (attempt-key event))
                                :let [peers (ineligible-peers by-node members node at false)]
                                :when (seq peers)]
                            (assoc (select-keys event [:node :id :at]) :peers peers))))
        path-errors (return-errors by-node members records kills returns start-claims whole-groups durable?)
        misplaced-wipes (when durable?
                          (for [{:keys [node id kind emptied-at]} attempts
                                :when (and (not= :empty kind) (some? emptied-at))]
                            {:node node, :id id, :reason :unexpected-wipe, :emptied-at emptied-at}))
        history-errors (into (vec (keep (fn [{:keys [invocation paired?]}]
                                         (when (and invocation (not paired?))
                                           (assoc (select-keys invocation [:f :time]) :reason :missing-result))) ops))
                             (concat (keep #(operation-error by-node kills durable? %) results)
                                     (map #(assoc (select-keys % [:f :time :value]) :reason :unconfirmed-group)
                                          unconfirmed-groups)
                                     (resume-errors by-node kills history)))
        load-end (:time (last (h/client-ops history)))
        missing-normal (vec (for [[node id :as key] (sort-by pr-str (set/difference start-keys kills))
                                  :let [attempt (sole (get records key))
                                        normal (when (shown-start? attempt) (observed-normal attempt))]
                                  :when (not (and normal (nat-int? load-end) (< (:time normal) load-end)))]
                              (assoc (select-keys attempt [:kind :started :normal]) :node node :id id)))
        missing-coverage (when (= #{:kill} faults)
                           (cond-> {:nodes (set/difference nodes (into #{} (map first) kills))
                                    :kinds (set/difference restart-kinds
                                                           (into #{} (map #(:kind (sole (get records %)))) launches))}
                             (and durable? (empty? whole-groups)) (assoc :whole-groups #{:all-nodes})))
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
                          (every? empty? [unmatched-kills unmatched-starts ledger-gaps aside ineligible
                                          history-errors path-errors misplaced-wipes])
                          (every? empty? (vals missing-coverage)))
             :durability durability, :events events, :whole-groups whole-groups
             :unmatched-kills unmatched-kills, :unmatched-starts unmatched-starts
             :ineligible (or ineligible []), :aside aside, :history-errors history-errors
             :return-errors (into path-errors misplaced-wipes)
             :ledger-gaps ledger-gaps, :missing-coverage missing-coverage}}))

(defn- repair-completion?
  "Jepsen's nemesis writes :info for both halves, including errors. Only the
  completion of a successful combined-package repair carries these results."
  [nodes kills? durable? {:keys [process type f value time error]}]
  (and (= :nemesis process) (= :info type) (not error) (integer? time) (not (neg? time))
       (case f
         :final-stop-partition (= :network-healed value)
         :final-resume         (and (map? value) (= nodes (set (keys value)))
                                    (every? (if kills? #{:resumed :down} #{:resumed})
                                            (vals value)))
         :final-start          (final-start-result? nodes durable? value)
         false)))

(defn- recovery
  "Check each invocation at or after the last final repair plus settling time."
  [{:keys [faults settle min-recovery-ok]}]
  (let [required (into #{} (map (comp second final-repairs)) faults)
        settle-nanos (gen/secs->nanos settle)]
    (reify checker/Checker
      (check [_ test history _]
        (let [kills? (contains? faults :kill)
              durable? (= :durable (:durability test))
              nodes (set (:nodes test))
              final-starts (when kills?
                             (into #{} (keep (fn [{:keys [result begin]}]
                                             (when (and begin (= :final-start (:f result))) result)))
                                   (crash-ops history)))
              repairs (into {} (comp (filter #(contains? required (:f %)))
                                     (filter #(or (not= :final-start (:f %))
                                                  (contains? final-starts %)))
                                     (filter #(repair-completion? nodes kills? durable? %))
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
