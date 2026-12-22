(ns vsr.kv.nodes-test
  "Unit tests pin the partition targets, namespace boundary and error
  propagation without a packet filter. The opt-in main probes actual directed
  links under `cluster`: put the Leiningen classpath on Java's classpath and
  run clojure.main -m vsr.kv.nodes-test. The probe needs Python 3 and nftables."
  (:require [clojure.java.io :as io]
            [clojure.java.shell :as shell]
            [clojure.string :as str]
            [clojure.test :refer [deftest is testing]]
            [jepsen [nemesis :as nemesis]
                    [net :as net]
                    [random :as random]]
            [jepsen.nemesis.combined :as combined]
            [vsr.kv :as kv]
            [vsr.kv.db :as db]
            [vsr.kv.nodes :as nodes])
  (:import (java.lang ProcessBuilder$Redirect)
           (java.util.concurrent TimeUnit)))

(def ^:private cluster {:nodes nodes/names, :net nodes/net})

(deftest a-drop-uses-the-receiving-namespace-and-the-source-address
  (let [calls (atom [])]
    (with-redefs [nodes/enter (fn [node] ["nsenter" (str "--net=ns/" node)])
                  shell/sh (fn [& args]
                             (swap! calls conj args)
                             {:exit 0})]
      (net/drop! nodes/net cluster "n3" "n2")
      (is (= 1 (count @calls)))
      (let [[nsenter namespace nft flag stdin input rules] (first @calls)]
        (is (= ["nsenter" "--net=ns/n2" "nft" "-f" "-" :in]
               [nsenter namespace nft flag stdin input]))
        (is (str/includes? rules "ip saddr"))
        (is (str/includes? rules "10.77.0.3"))
        (is (not (re-find #"10\.77\.0\.(1|2|254)\b" rules)))))))

(deftest a-failed-firewall-command-is-not-a-successful-fault-operation
  (with-redefs [nodes/enter vector
                shell/sh (fn [& _] {:exit 1 :err "nft not permitted"})]
    (is (thrown-with-msg? clojure.lang.ExceptionInfo #"nft not permitted"
                          (net/drop! nodes/net cluster "n1" "n2")))
    (is (thrown-with-msg? clojure.lang.ExceptionInfo #"nft not permitted"
                          (net/heal! nodes/net cluster)))))

(deftest packet-shaping-is-unsupported
  (doseq [operation [#(net/slow! nodes/net cluster)
                     #(net/slow! nodes/net cluster {})
                     #(net/flaky! nodes/net cluster)
                     #(net/fast! nodes/net cluster)
                     #(net/shape! nodes/net cluster ["n1"] {})]]
    (is (thrown? UnsupportedOperationException (operation)))))

(deftest partition-workloads-offer-each-target-once
  (let [partition-package combined/partition-package]
    (doseq [faults [#{:partition} #{:partition :pause}]]
      (testing (pr-str faults)
        (let [choices (atom [])]
          (with-redefs [combined/partition-package
                        (fn [options]
                          (swap! choices conj (get-in options [:partition :targets]))
                          (partition-package options))]
            (#'kv/fault-package (db/servers) faults 10 :replicated))
          (is (= [{:one 1, :majorities-ring 1, :bridge 1}]
                 (mapv frequencies @choices))))))))

(deftest bridge-blocks-one-pair-in-both-directions
  (let [calls (atom [])
        {:keys [nemesis]} (#'kv/fault-package (db/servers) #{:partition} 10 :replicated)]
    ; Drive each possible bridge node without depending on a sampled shuffle.
    (with-redefs [nodes/enter vector
                  shell/sh (fn [& args]
                             (swap! calls conj args)
                             {:exit 0})]
      (let [partitioner (nemesis/setup! nemesis cluster)]
        (try
          (doseq [[order expected]
                  [[["n1" "n2" "n3"] {"n1" #{"n3"}, "n3" #{"n1"}}]
                   [["n2" "n3" "n1"] {"n1" #{"n2"}, "n2" #{"n1"}}]
                   [["n3" "n1" "n2"] {"n2" #{"n3"}, "n3" #{"n2"}}]]]
            (testing (pr-str expected)
              (reset! calls [])
              (with-redefs [random/shuffle (constantly order)]
                (let [op (nemesis/invoke! partitioner cluster
                           {:type :info, :f :start-partition, :value :bridge})]
                  (is (= [:isolated expected] (:value op)))))
              (is (= (count expected) (count @calls)))
              (is (= (into {} (for [[dest sources] expected]
                               [dest (set (map nodes/addresses sources))]))
                     (into {} (for [[dest _ _ _ _ rules] @calls]
                                [dest (set (re-seq #"10\.77\.0\.\d+" rules))]))))))
          (finally
            (nemesis/teardown! partitioner cluster)))))))

(def ^:private receiver
  "A ready line, then the addresses of datagrams that made it to this node.
  Wait for stdin to close before draining the socket so that the receive
  timeout starts after the probes have been sent."
  "import socket, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(('0.0.0.0', 7099))
print('ready', flush=True)
sys.stdin.read()
s.settimeout(0.5)
while True:
    try:
        print(s.recvfrom(64)[1][0])
    except socket.timeout:
        break")

(def ^:private sender
  "import socket, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for i in range(3):
    s.sendto(b'probe', (sys.argv[1], 7099))")

(def ^:private sources
  (assoc nodes/addresses "client" "10.77.0.254"))

(defn- probe-command [node & words]
  (into (if (= "client" node) [] (nodes/enter node)) words))

(defn- send-probes! [source dest]
  (let [result (apply shell/sh (probe-command source "python3" "-c" sender (sources dest)))]
    (when-not (zero? (:exit result))
      (throw (ex-info "Couldn't send UDP probes" (assoc result :source source :dest dest))))))

(defn- cuts-to [dest]
  (let [command (probe-command dest "python3" "-c" receiver)
        process (.start (doto (ProcessBuilder. ^java.util.List command)
                          (.redirectError ProcessBuilder$Redirect/INHERIT)))
        peers (remove #{dest} (keys sources))]
    (try
      (with-open [stdout (io/reader (.getInputStream process))]
        (when-not (= "ready" (.readLine stdout))
          (throw (ex-info "UDP receiver failed to start" {:dest dest})))
        (doseq [source peers]
          (send-probes! source dest))
        (.close (.getOutputStream process))
        (when-not (and (.waitFor process 5 TimeUnit/SECONDS)
                       (zero? (.exitValue process)))
          (throw (ex-info "UDP receiver failed" {:dest dest})))
        (let [received (set (line-seq stdout))]
          (for [source peers :when (not (received (sources source)))]
            [source dest])))
      (finally
        (.destroyForcibly process)))))

(defn- observe! [stage expected]
  (let [cuts (into (sorted-set) (mapcat cuts-to (keys sources)))]
    (println stage "observed cuts [source destination]:" (vec cuts))
    (when-not (= expected cuts)
      (throw (ex-info "UDP cuts differ from the expected set"
                      {:stage stage, :expected expected, :observed cuts})))
    cuts))

(defn- target! [partitioner target]
  (let [{[_ grudge] :value} (nemesis/invoke! partitioner cluster
                              {:type :info, :f :start-partition, :value target})
        expected (set (for [[dest sources] grudge, source sources]
                        [source dest]))
        cuts (observe! target expected)
        reverse-cuts (set (map (comp vec reverse) cuts))]
    (when-not (case target
                :one (and (= 4 (count cuts))
                          (= cuts reverse-cuts)
                          (= [1 1 2] (sort (vals (frequencies (map first cuts))))))
                :majorities-ring (and (= 3 (count cuts))
                                      (= (set nodes/names) (set (map first cuts))
                                         (set (map second cuts)))
                                      (not-any? reverse-cuts cuts)))
      (throw (ex-info "Unexpected three-node partition" {:target target :cuts cuts})))
    (nemesis/invoke! partitioner cluster {:type :info, :f :stop-partition})
    (observe! (str target " healed") #{})))

(defn -main [& _]
  (when-not (System/getenv "VSR_NETNS")
    (throw (ex-info "Run this probe under tests/jepsen/cluster" {})))
  (try
    (let [partitioner (nemesis/setup! (combined/partition-nemesis nil) cluster)]
      (try
        (observe! :baseline #{})
        (doseq [target [:one :majorities-ring]]
          (target! partitioner target))
        (dotimes [_ 2]
          (net/drop! nodes/net cluster "n3" "n2"))
        (net/drop! nodes/net cluster "n1" "n2")
        (observe! :repeated-and-partial #{["n1" "n2"] ["n3" "n2"]})
        (dotimes [_ 2]
          (net/heal! nodes/net cluster))
        (observe! :repeated-heal #{})
        (finally
          (nemesis/teardown! partitioner cluster))))
    (finally
      (shutdown-agents))))
