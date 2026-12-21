(ns vsr.kv.progress-clock
  "Temporary clock calibration for the hosted partition comparison."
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

(defn observe [delegate]
  (reify nemesis/Nemesis
    (setup! [_ test]
      (anchor! :begin test)
      (let [ready (nemesis/setup! delegate test)]
        (if (satisfies? nemesis/Nemesis ready) (observe ready) ready)))
    (invoke! [_ test op]
      (nemesis/invoke! delegate test op))
    (teardown! [_ test]
      (anchor! :end test)
      (nemesis/teardown! delegate test))
    nemesis/Reflection
    (fs [_] (nemesis/fs delegate))))
