(ns vsr.kv.peer-sockets
  "Read-only TCP snapshots in the node's network namespace. The artifact is
   independent of the server logs and of the Jepsen verdict."
  (:require [clojure.string :as str]
            [clojure.tools.logging :refer [warn]]
            [vsr.kv.nodes :as nodes])
  (:import (java.io File)
           (java.lang ProcessBuilder$Redirect)
           (java.util List)
           (java.util.concurrent TimeUnit)))

(defn- peer-filter [node]
  (str/join " or "
    (for [peer nodes/names
          :when (not= node peer)
          [src dst] [[(nodes/peer-address node) (nodes/addresses peer)]
                     [(nodes/addresses node) (nodes/peer-address peer)]]]
      (str "( src " src " and dst " dst " )"))))

(defn- run-ss! [node ^File log]
  (let [command (into (nodes/enter node)
                      ["ss" "-Htn4oieO" "state" "connected" (peer-filter node)])
        process (.start (doto (ProcessBuilder. ^List command)
                          (.redirectErrorStream true)
                          (.redirectOutput (ProcessBuilder$Redirect/appendTo log))))]
    ; nsenter only enters a network namespace and execs ss, so there is no
    ; sampler shell or subprocess to outlive this process. Stream to the log
    ; rather than losing already written output on a timeout or nonzero exit.
    (try
      (if (.waitFor process 1 TimeUnit/SECONDS)
        (let [status (.exitValue process)]
          (if (zero? status) "ok" (str "exit-" status)))
        "timeout")
      (finally
        (when (.isAlive process)
          (.destroyForcibly process)
          (.waitFor process))))))

(defn- sample! [node log]
  (spit log (str "--- sample begin epoch-ms=" (System/currentTimeMillis) " ---\n")
        :append true)
  (let [status (try
                 (run-ss! node log)
                 (catch Exception e
                   (spit log (str "ss: " (ex-message e) "\n") :append true)
                   "error"))]
    (spit log (str "\n--- sample end epoch-ms=" (System/currentTimeMillis)
                   " status=" status " ---\n")
          :append true)))

(defn start!
  "Start one worker per node. A stop request wakes it between samples."
  [node log]
  (let [stop (promise)]
    {:stop stop
     :worker (future
               (try
                 (loop []
                   (when-not (realized? stop)
                     (sample! node log)
                     (when-not (deref stop 1000 false)
                       (recur))))
                 (spit log "--- sampler stopped ---\n" :append true)
                 (catch Exception e
                   (warn e "Peer socket sampling failed for" node))))}))

(defn stop! [{:keys [stop worker]}]
  (deliver stop true)
  @worker)
