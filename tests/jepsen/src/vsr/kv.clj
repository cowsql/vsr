(ns vsr.kv
  "Jepsen over the key-value service of examples/kv: three `kv serve` processes
  on the nodes of tests/jepsen/cluster, ten `kv client` processes, transactions
  that append to lists and read them, and a check that the history is strictly
  serializable. Optionally tests partitions, pauses, kills, and recovery.
  README.md says how to run it."
  (:require [clojure.java.io :as io]
            [clojure.set :as set]
            [clojure.string :as str]
            [jepsen [cli :as cli]
                    [core :as jepsen]
                    [generator :as gen]
                    [history :as h]
                    [nemesis :as nemesis]
                    [random :as random]
                    [tests :as tests]]
            [jepsen.nemesis.combined :as combined]
            [jepsen.tests.cycle.append :as append]
            [vsr.kv [checker :as checker]
                    [client :as client]
                    [db :as db]
                    [kill :as kill]
                    [nodes :as nodes]])
  (:gen-class))

(defn- transactions
  "Elle's append stream, within the service's limits on transactions and lists."
  []
  (:generator (append/test {:min-txn-length     1
                            :max-txn-length     4
                            :max-writes-per-key 32})))

(defn- load-generator [rate txns]
  (gen/clients (gen/stagger (/ rate) txns)))

(defn- shared-stream
  "A single cursor for the load generators before and after the final repairs.
  Jepsen may ask for an operation speculatively: advance only when its
  interpreter dispatches the invocation and sends us that event."
  [txns]
  (let [cursor (atom txns)]
    (gen/on-update (fn [gen _ _ op]
                     (when (h/invoke? op)
                       (swap! cursor rest))
                     gen)
                   #(first @cursor))))

(defn- with-bridge
  "Jepsen 0.3.16 provides a bridge grudge but not a :bridge partition spec."
  [partitioner]
  (reify
    nemesis/Reflection
    (fs [_] (nemesis/fs partitioner))

    nemesis/Nemesis
    (setup! [_ test] (with-bridge (nemesis/setup! partitioner test)))
    (invoke! [_ test {:keys [f value] :as op}]
      (nemesis/invoke! partitioner test
        (if (and (= :start-partition f) (= :bridge value))
          (assoc op :value (nemesis/bridge (random/shuffle (:nodes test))))
          op)))
    (teardown! [_ test] (nemesis/teardown! partitioner test))))

(def ^:private partition-targets [:one :majorities-ring :bridge])

(defn- fault-package [db faults interval durability]
  (let [options {:db db, :faults faults, :interval interval
                 :partition {:targets partition-targets}
                 :pause     {:targets [:one :all]}}
        ; Disabled packages must not set up their controls (e.g. shaping).
        packages (cond-> []
                   (faults :partition) (conj (update (combined/partition-package options)
                                                      :nemesis with-bridge))
                   (faults :pause)     (conj (combined/db-package options))
                   (faults :kill)      (conj (kill/package (:crashes db) interval durability)))
        {:keys [nemesis] :as package} (combined/compose-packages packages)
        fs (remove #{:start :kill} (nemesis/fs nemesis))
        final-fs (into {} (map checker/final-repairs) faults)
        aliases (merge (zipmap fs fs) (set/map-invert final-fs))]
    ; Route the final aliases through the same instance and keep the aliases
    ; on completions, so even history.txt distinguishes them from timed repairs.
    (-> package
        (assoc :nemesis (nemesis/compose {aliases nemesis}))
        (update :final-generator #(gen/f-map final-fs %)))))

(defn- fault-load
  "Drain the timed load, run all final repairs, then load through settling and
  recovery. `phases` waits for in-flight operations between phases."
  [{:keys [rate time-limit settle recovery]} {:keys [generator final-generator]}]
  (let [load (load-generator rate (shared-stream (transactions)))]
    (gen/phases
      (gen/time-limit time-limit (gen/any load (gen/nemesis generator)))
      (gen/nemesis final-generator)
      (gen/time-limit (+ settle recovery) load))))

(defn kv-test
  "Jepsen's test map, from the options of the command line."
  [{:keys [faults nemesis-interval rate time-limit durability]
    :or {durability :replicated}
    :as options}]
  (let [options (assoc options :durability durability)
        db (db/servers)
        package (when (seq faults) (fault-package db faults nemesis-interval durability))]
    (merge tests/noop-test
           options
           {:name        "kv"
            :nodes       nodes/names
            :concurrency 10
            :remote      (nodes/map->Namespaces {})
            :db          db
            :client      (client/client)
            :checker     (checker/checker options)
            ; Two lines for each operation, which history.txt has too.
            :logging     {:overrides {"jepsen.print" :warn}}}
           (if package
             {:net nodes/net
              :nemesis (:nemesis package)
              :generator (fault-load options package)}
             {:generator (gen/time-limit time-limit (load-generator rate (transactions)))}))))

(def ^:private options
  [cli/help-opt
   [nil "--kv PATH" "The program examples/kv of a build directory. Required"
    :parse-fn #(.getCanonicalPath (io/file %))
    :validate [#(.canExecute (io/file %)) "Must be a program"]
    :missing "--kv PATH is required"]
   [nil "--durability MODE" "Server durability: replicated or durable"
    :default :replicated
    :parse-fn {"replicated" :replicated, "durable" :durable}
    :validate [#{:replicated :durable} "Use replicated or durable"]]
   [nil "--time-limit N" "Seconds of load (with faults, before final cleanup)"
    :default 30
    :parse-fn parse-long
    :validate [(fnil pos? 0) "Must be a positive integer"]]
   [nil "--rate N" "Target mean transactions per second over all clients"
    :default 200
    :parse-fn parse-long
    :validate [(fnil pos? 0) "Must be a positive integer"]]
   [nil "--min-ok N" "Fewer :ok transactions than this fail the run"
    :default 1000
    :parse-fn parse-long
    :validate [(fnil nat-int? -1) "Must be an integer, 0 or more"]]
   [nil "--nemesis FAULTS" "Comma-separated fault names: partition,pause,kill (default: no faults)"
    :id :faults
    :default #{}
    :parse-fn #(into #{} (map keyword) (str/split % #"," -1))
    :validate [#(and (seq %) (every? #{:partition :pause :kill} %)) "Use partition, pause, and/or kill"]]
   [nil "--nemesis-interval N" "Seconds between replicated kill cycles, basis for durable crash spacing, or mean seconds between partition or pause operations"
    :default 10
    :parse-fn parse-long
    :validate [(fnil pos? 0) "Must be a positive integer"]]
   [nil "--settle N" "Seconds of settling under load after final cleanup"
    :default 15
    :parse-fn parse-long
    :validate [(fnil nat-int? -1) "Must be an integer, 0 or more"]]
   [nil "--recovery N" "Seconds of recovery load after settling"
    :default 10
    :parse-fn parse-long
    :validate [(fnil pos? 0) "Must be a positive integer"]]
   [nil "--min-recovery-ok N" "Minimum :ok transactions invoked after settling"
    :default 500
    :parse-fn parse-long
    :validate [(fnil pos? 0) "Must be a positive integer"]]])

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
