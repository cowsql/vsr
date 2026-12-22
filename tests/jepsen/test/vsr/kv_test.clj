(ns vsr.kv-test
  "The Jepsen CLI selects one mode and records it in the test map."
  (:require [clojure.test :refer [deftest is]]
            [clojure.tools.cli :as cli]
            [jepsen [generator :as gen] [nemesis :as nemesis]]
            [jepsen.generator.test :as gt]
            [vsr.kv :as kv]))

(deftest durability-option
  (doseq [[args mode] [[[] :replicated]
                       [["--durability" "replicated"] :replicated]
                       [["--durability" "durable"] :durable]]]
    (let [{:keys [errors options]} (cli/parse-opts (into ["--kv" "/bin/true"] args) @#'kv/options)]
      (is (empty? errors))
      (is (= mode (:durability options)))
      (is (= mode (:durability (kv/kv-test options))))))
  (let [{:keys [errors]} (cli/parse-opts ["--kv" "/bin/true" "--durability" "other"] @#'kv/options)]
    (is (some #(re-find #"--durability" %) errors)))
  (is (= :replicated (:durability (kv/kv-test {:faults #{}, :time-limit 30, :rate 200})))))

(defn- timed-faults [faults durability]
  (let [test (kv/kv-test {:faults faults, :nemesis-interval 10, :time-limit 60,
                          :rate 20, :settle 1, :recovery 1, :durability durability})
        ops (gt/quick-ops test (gen/context test) (:generator test))]
    {:fs (nemesis/fs (:nemesis test))
     :ops (filter #(and (= :info (:type %)) (= :nemesis (:process %))) ops)}))

(deftest durable-schedule-leaves-room-for-whole-return-and-both-disk-kinds
  (doseq [faults [#{:kill} #{:kill :partition :pause}]]
    (let [{:keys [fs ops]} (timed-faults faults :durable)
          crashes (filter (comp #{:kill-group :kill-one :restart-one} :f) ops)
          [whole & later] crashes]
      (is (contains? fs :kill-group))
      (is (= :kill-group (:f whole)))
      (is (nil? (:value whole)))
      (is (< (:time whole) 5000000000))
      ; Three returning members, then two ordinary turns (kept and empty).
      (is (= [:restart-one :restart-one :restart-one :kill-one :restart-one :kill-one :restart-one]
             (mapv :f (take 7 later))))
      (is (< (:time (nth later 6)) 30000000000))
      (is (some #(= :kill-group (:f %)) later) "another opportunity for a pair"))))

(deftest replicated-schedule-keeps-its-operations-and-interval
  (let [{:keys [fs ops]} (timed-faults #{:kill} :replicated)
        phases (take 4 ops)]
    (is (not (contains? fs :kill-group)))
    (is (= [:kill-one :restart-one :kill-one :restart-one] (mapv :f phases)))
    (is (= [0 5000000000 10000000000 15000000000] (mapv :time phases)))))
