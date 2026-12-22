(ns vsr.kv.db
  "The three `kv serve` processes. Each node has a directory in the run's own,
  under store/, with what the checker wants to know of its server:

    server.log     what it wrote to stderr
    server.exit    its exit status, once it has ended
    server.early   there if it had ended before its SIGTERM

  beside its process ID in server.pid and, while it runs, its store in data/.
  Kill runs instead keep attempt-specific evidence, exposed by starts."
  (:require [clojure.java.io :as io]
            [clojure.string :as str]
            [clojure.tools.logging :refer [info warn]]
            [jepsen [client :as client]
                    [control :as c]
                    [db :as db]
                    [store :as store]]
            [vsr.kv.client :as kv-client]
            [vsr.kv.kill :as kill]
            [vsr.kv.nodes :as nodes]
            [vsr.kv.peer-sockets :as peer-sockets])
  (:import (java.io File IOException)
           (java.net Socket)))

(def start-ms "The group answers within this." 60000)
(def stop-ms "A server ends this soon after SIGTERM." 30000)

(defn- file ^File [test node name]
  (.getCanonicalFile (store/path! test node name)))

(defn- read-number
  "The number in a file, or nil as long as it isn't there."
  [^File f]
  (when (.exists f)
    (parse-long (str/trim (slurp f)))))

(defn exit-status
  "Of a node's server, or nil as long as it runs."
  [test node]
  (read-number (file test node "server.exit")))

(defn ended-early? [test node]
  (.exists (file test node "server.early")))

(defn starts
  "The per-attempt evidence retained for a node of a kill run, in id order.
   :log is the attempt's server.log File, or nil if it is missing."
  [test node]
  (kill/starts test node))

(defn- await-number
  "The number in a file once it is there, or nil when that takes too long."
  [f timeout-ms]
  (let [deadline (+ (System/nanoTime) (* timeout-ms 1000000))]
    (loop []
      (or (read-number f)
          (when (neg? (- (System/nanoTime) deadline))
            (Thread/sleep 20)
            (recur))))))

(def ^:private supervise
  "A shell script. It leaves a shell behind, the server's parent, which waits for
  the server and writes down how it ended."
  "cd \"$1\" || exit
   shift
   {
     \"$@\" 2>server.log &
     echo $! >server.pid
     wait $!
     echo $? >server.exit
   } </dev/null >/dev/null 2>&1 &")

(defn- start! [test node]
  (let [data (file test node "data")]
    (io/make-parents data)
    (.mkdir data)
    (c/exec :sh :-c supervise "sh" (.getParent data)
            "env" (for [[k v] kv-client/environment] (str k "=" v))
            (:kv test) "serve" (inc (.indexOf ^java.util.List nodes/names node))
            (.getPath data) (nodes/client-address node)
            (map nodes/peer-address nodes/names))
    (when-not (await-number (file test node "server.pid") start-ms)
      (throw (ex-info "The server doesn't start" {:node node})))))

(defn- listens?
  "Whether a node's server takes clients. Two servers are a group, so an answer
  alone says nothing of the third."
  [node]
  (try
    (with-open [_ (Socket. ^String (nodes/addresses node)
                           (int nodes/client-port))]
      true)
    (catch IOException _ false)))

(defn- answers? [test node]
  (let [client (client/open! (:client test) test node)]
    (try
      (= "ok get ready" (kv-client/ask! client "get ready"))
      (finally
        (client/close! client test)))))

(defn- await-group!
  "Until the node's server listens and a client has its transaction committed."
  [test node]
  (let [deadline (+ (System/nanoTime) (* start-ms 1000000))]
    (loop []
      (when-let [{:keys [status log]}
                 (if (contains? (:faults test) :kill)
                   (kill/startup-exit (:crashes (:db test)) node)
                   (when-let [status (exit-status test node)]
                     {:status status, :log (file test node "server.log")}))]
        (throw (ex-info (str "The server of " node " ended with status " status
                             " while the group was starting:\n" (slurp log))
                        {:node node, :status status})))
      (when-not (and (listens? node) (answers? test node))
        (when (neg? (- deadline (System/nanoTime)))
          (throw (ex-info "The group doesn't answer" {:node node})))
        (Thread/sleep 20)
        (recur)))))

(defn- send-signal! [signal pid]
  (when-not (and pid (pos? pid))
    (throw (ex-info "No positive PID for the server" {:signal signal :pid pid})))
  (c/exec :kill (str "-" signal) pid))

(defn- signal!
  "Whether there was a process to take it."
  [signal pid]
  (try
    (send-signal! signal pid)
    true
    (catch clojure.lang.ExceptionInfo _ false)))

(defn- signal-server! [test node signal]
  (let [pid (read-number (file test node "server.pid"))]
    (when (exit-status test node)
      (throw (ex-info "The server has already exited" {:node node :signal signal})))
    (send-signal! signal pid)))

(defn- stop!
  "Ends the server of a node, if one was started, and waits for its end. The
  node has its data/ from just before the start until here."
  [test node]
  (let [data   (file test node "data")
        status (file test node "server.exit")]
    (when (.exists data)
      ; A start that another node's failure interrupted may still be going on.
      (when-let [pid (await-number (file test node "server.pid") stop-ms)]
        ; Teardown can run before the nemesis resumes this server. Check again
        ; before SIGTERM in case resuming let the server exit on its own.
        (when-not (exit-status test node)
          (signal! "CONT" pid))
        (when (or (exit-status test node)
                  (not (signal! "TERM" pid)))
          (spit (file test node "server.early") ""))
        (when-not (await-number status stop-ms)
          (warn "The server doesn't end at SIGTERM: killed")
          (signal! "KILL" pid)
          (await-number status stop-ms))
        (info "The server ended with status" (exit-status test node)))
      ; It is large, and nothing starts from it again.
      (c/exec :rm :-rf (.getPath data)))))

(defn- start-sampler! [samplers test node]
  (when (seq (:faults test))
    (try
      (swap! samplers assoc node (peer-sockets/start! node (file test node "peer-sockets.log")))
      (catch Exception e
        (warn e "Unable to start peer socket sampling for" node)))))

(defn- stop-sampler! [samplers node]
  (let [[before _] (swap-vals! samplers dissoc node)]
    (when-let [sampler (get before node)]
      (try
        (peer-sockets/stop! sampler)
        (catch Exception e
          (warn e "Unable to join peer socket sampler for" node))))))

(defrecord Servers [samplers crashes]
  db/DB
  (setup! [_ test node]
    (start-sampler! samplers test node)
    (try
      (if (contains? (:faults test) :kill)
        (kill/found! crashes test node)
        (start! test node))
      (await-group! test node)
      (catch Throwable t
        (stop-sampler! samplers node)
        (throw t))))

  ; Jepsen comes here first of all, with no server yet, and again when the load
  ; is over or anything has thrown. Diagnostics never delay the server signals.
  (teardown! [_ test node]
    (try
      (if (contains? (:faults test) :kill)
        (kill/stop! crashes test node)
        (stop! test node))
      (finally (stop-sampler! samplers node))))

  db/Pause
  (pause! [_ test node]
    (if (contains? (:faults test) :kill)
      (kill/pause-or-resume! crashes node :pause)
      (do (signal-server! test node "STOP") :paused)))

  (resume! [_ test node]
    (if (contains? (:faults test) :kill)
      (kill/pause-or-resume! crashes node :resume)
      (do (signal-server! test node "CONT") :resumed))))

(defn servers []
  (->Servers (atom {}) (kill/controller)))
