(ns vsr.kv.nodes
  "The three nodes that tests/jepsen/cluster makes, and a Remote that runs
  Jepsen's commands on them. A node is a network namespace and nothing more: the
  files and the processes are this host's."
  (:require [clojure.java.shell :refer [sh]]
            [jepsen.control.core :as control]))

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
