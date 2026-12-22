(ns vsr.kv.nodes
  "The three nodes that tests/jepsen/cluster makes, a Remote that runs
  Jepsen's commands on them, and a Net that cuts peer traffic between them.
  A node is a network namespace: the files and processes are shared."
  (:require [clojure.java.shell :refer [sh]]
            [clojure.string :as str]
            [jepsen.control.core :as control]
            [jepsen.net.proto :as net]))

(def addresses
  "As tests/jepsen/cluster gives them out."
  (sorted-map "n1" "10.77.0.1"
              "n2" "10.77.0.2"
              "n3" "10.77.0.3"))

(def names (vec (keys addresses)))

(def client-port 7100)

(defn peer-address [node]
  (str (addresses node) ":7000"))

(defn client-address [node]
  (str (addresses node) ":" client-port))

(defn replica-id [node]
  (inc (.indexOf ^java.util.List names node)))

(defn server-command
  "The same server argv for both launchers. The test map fixes the mode."
  [test node command data]
  (into [(:kv test) command]
        (concat (case (:durability test :replicated)
                  :replicated []
                  :durable ["--durable"])
                [(replica-id node) data (client-address node)]
                (map peer-address names))))

(defn enter
  "The words of a command that runs another one on a node."
  [node]
  (let [directory (System/getenv "VSR_NETNS")]
    (when-not directory
      (throw (ex-info "VSR_NETNS isn't set: run this in tests/jepsen/cluster"
                      {:node node})))
    ["nsenter" (str "--net=" directory "/" node)]))

(defn- copy! [from to]
  (control/throw-on-nonzero-exit
    (apply sh "cp" "-r" "--" (concat from [to]))))

(defrecord Namespaces [node]
  control/Remote
  (connect [this {:keys [host]}]
    (assoc this :node host))

  (disconnect! [_])

  (execute! [_ _ {:keys [cmd in] :as action}]
    (merge action (apply sh (concat (enter node) ["sh" "-c" cmd :in in]))))

  (upload! [_ _ local-paths remote-path _]
    (copy! local-paths remote-path))

  (download! [_ _ remote-path local-path _]
    (copy! [remote-path] local-path)))

(defn- node-ip [node]
  (or (when (string? node) (addresses node))
      (throw (ex-info "Not a server node" {:node node}))))

(defn- nft! [node rules]
  (node-ip node)
  (let [result (apply sh (concat (enter node) ["nft" "-f" "-" :in rules]))]
    (control/throw-on-nonzero-exit
      (assoc result :host node :action {:cmd "nft -f -", :in rules}))))

(defn- cut! [dest sources]
  (when (seq sources)
    ; Rebuild the input rule without clearing the set, so additional cuts keep
    ; previous ones and repeats do not grow it. Do this in one transaction.
    (nft! dest
          (str "add table ip vsr_jepsen\n"
               "add set ip vsr_jepsen blocked { type ipv4_addr; }\n"
               "add chain ip vsr_jepsen inbound { type filter hook input priority filter; policy accept; }\n"
               "flush chain ip vsr_jepsen inbound\n"
               "add rule ip vsr_jepsen inbound ip saddr @blocked drop\n"
               "add element ip vsr_jepsen blocked { "
               (str/join ", " (distinct (map node-ip sources))) " }\n"))))

(defn- unsupported-shaping! []
  (throw (UnsupportedOperationException. "The namespace Net only supports partitions")))

(def net
  "Drops only named peers' IPv4 packets at the receiving node. The outer
  namespace is not a peer. Packet shaping is not supported."
  (reify
    net/Net
    (drop! [_ _ src dest]
      (cut! dest [src]))
    (heal! [_ test]
      (doseq [node (:nodes test)]
        ; Adding before deleting makes an already absent table safe to heal.
        ; The transaction touches only our own table in this node's namespace.
        (nft! node "add table ip vsr_jepsen\ndelete table ip vsr_jepsen\n")))
    (slow! [_ _] (unsupported-shaping!))
    (slow! [_ _ _] (unsupported-shaping!))
    (flaky! [_ _] (unsupported-shaping!))
    (fast! [_ _] (unsupported-shaping!))
    (shape! [_ _ _ _] (unsupported-shaping!))

    net/PartitionAll
    (drop-all! [_ _ grudge]
      (doseq [[dest sources] grudge]
        (cut! dest sources)))))
