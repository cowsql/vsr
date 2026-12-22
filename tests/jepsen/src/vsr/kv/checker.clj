(ns vsr.kv.checker
  "What makes a run valid, including recovery after injected faults."
  (:require [clojure.set :as set]
            [clojure.string :as str]
            [jepsen [checker :as checker]
                    [generator :as gen]
                    [history :as h]
                    [store :as store]]
            [jepsen.tests.cycle.append :as append]
            [vsr.kv.db :as db])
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

(defn- final-start-result? [nodes {:keys [result starts]}]
  (and (= :all-started result)
       (vector? starts) (<= (count starts) 1)
       (every? (fn [{:keys [node id kind]}]
                 (and (contains? nodes node) (pos-int? id) (#{:kept :empty} kind)))
               starts)))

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
              repairs (into {} (comp (filter #(contains? required (:f %)))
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
              repairs (if (and resume start (or (< (:time start) (:time resume))
                                                (not= resumed-down started)))
                        (dissoc repairs :final-resume)
                        repairs)
              missing (set/difference required (set (keys repairs)))]
          (if (seq missing)
            {:valid? false, :missing-cleanup missing}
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

(defn checker [{:keys [min-ok faults] :as options}]
  (let [faults? (boolean (seq faults))]
    (checker/compose
      (cond-> {:elle     (append/checker {:consistency-models [:strict-serializable]})
               :outcomes (outcomes min-ok faults?)
               :servers  servers}
        faults? (assoc :recovery (recovery options))))))
