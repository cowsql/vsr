(ns vsr.kv.progress-clock
  "Temporary clock calibration and receipt options for the hosted partition comparison."
  (:require [clojure.tools.logging :refer [warn]]
            [jepsen [nemesis :as nemesis]
                    [store :as store]
                    [util :as util]]))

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

(defn observe [delegate targets]
  (reify nemesis/Nemesis
    (setup! [_ test]
      (anchor! :begin test)
      (record-options! test targets)
      (let [ready (nemesis/setup! delegate test)]
        (if (satisfies? nemesis/Nemesis ready) (observe ready targets) ready)))
    (invoke! [_ test op]
      (nemesis/invoke! delegate test op))
    (teardown! [_ test]
      (anchor! :end test)
      (nemesis/teardown! delegate test))
    nemesis/Reflection
    (fs [_] (nemesis/fs delegate))))
