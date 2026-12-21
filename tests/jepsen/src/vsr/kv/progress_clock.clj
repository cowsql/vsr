(ns vsr.kv.progress-clock
  "Temporary clock calibration and receipt options for the hosted partition comparison."
  (:require [clojure.tools.logging :refer [warn]]
            [jepsen [generator :as gen]
                    [nemesis :as nemesis]
                    [store :as store]
                    [util :as util]])
  (:import (java.io RandomAccessFile)
           (java.nio MappedByteBuffer)
           (java.nio.channels FileChannel$MapMode)))

(defn requested? [faults]
  (and (contains? faults :partition)
       (= "1" (System/getenv "VSR_JEPSEN_PROGRESS_TRACE"))))

(defn- anchor! [phase test]
  (try
    ;; Jepsen binds the actual history origin around run-case!, including
    ;; nemesis setup and teardown. No event or timer needs to change.
    (let [origin util/*relative-time-origin*
          before (System/nanoTime)
          epoch-ms (System/currentTimeMillis)
          after (System/nanoTime)]
      (spit (store/path! test "progress-clock.edn")
            (str (pr-str {:phase phase :origin origin :before before
                          :epoch-ms epoch-ms :after after}) "\n")
            :append (= :end phase)))
    (catch Exception e
      (warn e "Unable to save comparison clock calibration"))))

(defn- record-options! [test targets]
  (try
    ;; The combined chooser draws uniformly from this list, not from its
    ;; distinct labels. Keep the weights tied to the list used for this run.
    (let [options (select-keys test [:kv :faults :nodes :concurrency :time-limit
                                    :rate :min-ok :nemesis-interval :settle
                                    :recovery :min-recovery-ok])]
      (spit (store/path! test "comparison-options.edn")
            (str (pr-str (assoc options :partition-weights (frequencies targets))) "\n")))
    (catch Exception e
      (warn e "Unable to save comparison options"))))

(defn gate-path [] (System/getenv "VSR_JEPSEN_AGGREGATE_GATE"))

(defn gate []
  (when-let [path (gate-path)]
    (try
      (with-open [f (RandomAccessFile. path "rw")]
        (when (= 3 (.length f))
          (.map (.getChannel f) FileChannel$MapMode/READ_WRITE 0 3)))
      (catch Exception e
        (warn e "Unable to open comparison boundary gate")))))

(defn- publish! [^MappedByteBuffer gate index]
  (when gate
    (try
      (.put gate (int index) (byte 1))
      (catch Exception e
        (warn e "Unable to publish comparison boundary")))))

(defn- final-heal? [{:keys [f type value error exception]}]
  (and (= f :final-stop-partition) (#{:ok :info} type)
       (= value :network-healed) (nil? error) (nil? exception)))

(defn observe-completion [delegate gate]
  ;; The interpreter has stamped the actual history completion at this
  ;; point. Forward every op and update unchanged, including invocations.
  (reify gen/Generator
    (op [_ test ctx]
      (when-let [[op next] (gen/op delegate test ctx)]
        [op (observe-completion next gate)]))
    (update [_ test ctx event]
      (when (and (= :nemesis (:process event)) (final-heal? event))
        (publish! gate 1))
      (observe-completion (gen/update delegate test ctx event) gate))))

(defn observe [delegate targets gate]
  (reify nemesis/Nemesis
    (setup! [_ test]
      (anchor! :begin test)
      (record-options! test targets)
      (let [ready (nemesis/setup! delegate test)]
        (if (satisfies? nemesis/Nemesis ready) (observe ready targets gate) ready)))
    (invoke! [_ test op]
      (let [done (nemesis/invoke! delegate test op)]
        (when (final-heal? done) (publish! gate 0))
        done))
    (teardown! [_ test]
      (publish! gate 2)
      (anchor! :end test)
      (nemesis/teardown! delegate test))
    nemesis/Reflection
    (fs [_] (nemesis/fs delegate))))
