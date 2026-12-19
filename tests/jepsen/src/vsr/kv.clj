(ns vsr.kv
  "Jepsen over the key-value service of examples/kv: three `kv serve` processes
  on the nodes of tests/jepsen/cluster, ten `kv client` processes, transactions
  that append to lists and read them, and a check that the history is strictly
  serializable. No faults. README.md says how to run it."
  (:require [clojure.java.io :as io]
            [jepsen [cli :as cli]
                    [core :as jepsen]
                    [generator :as gen]
                    [tests :as tests]]
            [jepsen.tests.cycle.append :as append]
            [vsr.kv [checker :as checker]
                    [client :as client]
                    [db :as db]
                    [nodes :as nodes]])
  (:gen-class))

(defn- load-generator
  "At most `rate` transactions a second, within the limits of examples/README.md:
  four operations in a transaction and 50 integers in a list."
  [{:keys [rate time-limit]}]
  (->> (append/test {:min-txn-length     1
                     :max-txn-length     4
                     :max-writes-per-key 32})
       :generator
       (gen/stagger (/ rate))
       gen/clients
       (gen/time-limit time-limit)))

(defn kv-test
  "Jepsen's test map, from the options of the command line."
  [options]
  (merge tests/noop-test
         options
         {:name        "kv"
          :nodes       nodes/names
          :concurrency 10
          :remote      (nodes/map->Namespaces {})
          :db          (db/->Servers)
          :client      (client/client)
          :generator   (load-generator options)
          :checker     (checker/checker options)
          ; Two lines for each operation, which history.txt has too.
          :logging     {:overrides {"jepsen.print" :warn}}}))

(def ^:private options
  [cli/help-opt
   [nil "--kv PATH" "The program examples/kv of a build directory. Required"
    :parse-fn #(.getCanonicalPath (io/file %))
    :validate [#(.canExecute (io/file %)) "Must be a program"]
    :missing "--kv PATH is required"]
   [nil "--time-limit N" "Seconds of load"
    :default 30
    :parse-fn parse-long
    :validate [(fnil pos? 0) "Must be a positive integer"]]
   [nil "--rate N" "Transactions a second, at most, over all clients"
    :default 200
    :parse-fn parse-long
    :validate [(fnil pos? 0) "Must be a positive integer"]]
   [nil "--min-ok N" "Fewer :ok transactions than this fail the run"
    :default 1000
    :parse-fn parse-long
    :validate [(fnil nat-int? -1) "Must be an integer, 0 or more"]]])

(def ^:private usage
  "Usage: vsr.kv test --kv PATH [OPTIONS ...]

Runs the test once, inside tests/jepsen/cluster. Exits 0 when the run is valid,
1 when it isn't, 2 when the check couldn't tell, 254 for wrong arguments, and
255 when the run itself failed.
")

(defn- run-test! [{:keys [options]}]
  (case (:valid? (:results (jepsen/run! (kv-test options))))
    true     nil
    :unknown (System/exit 2)
    (System/exit 1)))

(defn -main [& arguments]
  (cli/run! {"test" {:opt-spec options
                     :usage    usage
                     :run      run-test!}}
            arguments))
