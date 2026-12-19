(ns vsr.kv.checker
  "What makes a run valid. No fault is injected, so nothing may go wrong."
  (:require [clojure.java.io :as io]
            [clojure.string :as str]
            [jepsen [checker :as checker]
                    [history :as h]
                    [store :as store]]
            [jepsen.tests.cycle.append :as append]
            [vsr.kv.db :as db])
  (:import (java.io File)))

(defn- outcomes
  "Every client operation is :ok, and there are at least `min-ok`."
  [min-ok]
  (reify checker/Checker
    (check [_ _ history _]
      (let [{:keys [ok fail info] :or {ok 0, fail 0, info 0}}
            (frequencies (map :type (h/client-ops history)))]
        {:valid? (and (zero? fail) (zero? info) (<= min-ok ok))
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

(defn checker [{:keys [min-ok]}]
  (checker/compose
    {:elle     (append/checker {:consistency-models [:strict-serializable]})
     :outcomes (outcomes min-ok)
     :servers  servers}))
