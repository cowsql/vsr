(ns vsr.kv.kill
  "The process controller for runs with crashes. The controller serializes
   signals and launch changes. A node's attempt files are never reused, and
   the checker can read them with no controller or processes left."
  (:require [clojure.edn :as edn]
            [clojure.java.io :as io]
            [clojure.string :as str]
            [clojure.tools.logging :refer [warn]]
            [jepsen [control :as c]
                    [generator :as gen]
                    [nemesis :as nemesis]
                    [random :as random]
                    [store :as store]
                    [util :as util]]
            [vsr.kv [client :as client] [nodes :as nodes]])
  (:import (java.io File RandomAccessFile)
           (java.lang ProcessBuilder$Redirect ProcessHandle)
           (java.nio.file Files FileVisitOption NoSuchFileException)
           (java.util.concurrent TimeUnit)))

(def ^:private launch-ms 5000)
(def ^:private stop-ms 30000)
(def ^:private minimum-down-ns 1000000000)
(def ^:private retries 3)

(defn controller [] (atom {:nodes {}, :turn 0, :next-kind :kept}))

(defn- durable? [test] (= :durable (:durability test)))

(defn- path ^File [test node & names]
  (.getCanonicalFile (apply store/path test node names)))

(defn- artifact ^File [attempt name]
  (io/file (:directory @attempt) name))

(defn starts
  "Retained attempt evidence in id order. Nil evidence isn't an observation."
  [test node]
  (->> (.listFiles (path test node "attempts"))
       (keep (fn [^File dir]
               (when-let [id (and (.isDirectory dir) (parse-long (.getName dir)))]
                 (let [record (io/file dir "attempt.edn")
                       status (io/file dir "server.exit")
                       log (io/file dir "server.log")]
                   (assoc (when (.isFile record) (edn/read-string (slurp record)))
                          :id id
                          :status (when (.isFile status) (parse-long (str/trim (slurp status))))
                          :log (when (.isFile log) log))))))
       (sort-by :id)
       vec))

(defn- retain! [attempt evidence]
  (let [rec (select-keys (swap! attempt merge evidence)
                         [:id :kind :started :normal :at :end :aside :diagnostic :launched? :emptied-at])
        tmp (artifact attempt "attempt.edn.tmp")]
    (spit tmp (str (pr-str rec) "\n"))
    (when-not (.renameTo tmp (artifact attempt "attempt.edn"))
      (throw (ex-info "Couldn't retain the server's attempt evidence" {:attempt rec})))))

(defn- current [control node] (get-in @control [:nodes node]))

(defn- live-state
  "A Process tracks our child, not whatever might later get its PID. On Linux
   also rule out a zombie that hasn't been reaped by the JVM yet."
  [attempt]
  (when-let [^Process p (:process @attempt)]
    (when (.isAlive p)
      (try
        (let [stat (Files/readString (.toPath (io/file "/proc" (str (.pid p)) "stat")))
              state (.charAt stat (+ 2 (.lastIndexOf stat ")")))]
          (when (and (not (#{\Z \X \x} state)) (.isAlive p)) state))
        (catch NoSuchFileException _ nil)))))

(defn- read-status [node line]
  (when-let [[_ n state view primary committed]
             (re-matches #"kv (\d+): ([a-z ]+), view (\d+), primary (\d+), committed (\d+)" line)]
    (when (= (nodes/replica-id node) (parse-long n))
      {:state state, :view (parse-long view), :primary (parse-long primary),
       :committed (parse-long committed)})))

(defn- record-normal! [attempt committed]
  (retain! attempt {:normal {:time (util/relative-time-nanos), :committed committed}}))

(defn- scan!
  "Read only new, complete lines for this attempt. Record the first NORMAL
   observed, not the last one in the log after the load stops."
  [test node attempt]
  ; Founding setup precedes Jepsen's clock. A real line read there can
  ; seed the first in-test observation, but not a fabricated time zero.
  (when (and util/*relative-time-origin* (not (:normal @attempt)))
    (when-let [committed (:founding-normal @attempt)]
      (record-normal! attempt committed)))
  (with-open [log (RandomAccessFile. (artifact attempt "server.log") "r")]
    (.seek log (:offset @attempt))
    (let [end (.length log)]
      (loop []
        (when (< (.getFilePointer log) end)
          (when-let [line (.readLine log)]
            (let [next (.getFilePointer log)]
              (.seek log (dec next))
              (when (and (<= next end) (= 10 (.read log)))
                (swap! attempt assoc :offset next)
                (when (str/starts-with? line (str "kv " (nodes/replica-id node) ": started over "))
                  (swap! attempt assoc :startup? true))
                (when-let [status (read-status node line)]
                  (swap! attempt assoc :latest status)
                  (when (and (= "normal" (:state status)) (not (:normal @attempt)))
                    (cond
                      (or (:started @attempt) (and (durable? test) util/*relative-time-origin*))
                      (record-normal! attempt (:committed status))

                      (and (durable? test) (not (:founding-normal @attempt)))
                      (swap! attempt assoc :founding-normal (:committed status)))))
                (recur)))))))))

(defn observe! [control test]
  (locking control
    (let [live (vec (for [node (:nodes test)
                          :let [attempt (current control node)]
                          :when (and attempt (not (:end @attempt)) (live-state attempt))]
                      [node attempt]))]
      (doseq [[node attempt] live] (scan! test node attempt))
      (boolean (seq live)))))

(defn- aside [test node]
  (with-open [entries (Files/list (.toPath (path test node "data")))]
    (->> (iterator-seq (.iterator entries))
         (map #(str (.getFileName ^java.nio.file.Path %)))
         (filter #(re-matches #"(?:log|clients-[0-9a-f]{32})\.[0-9a-f]{16}" %))
         sort vec)))

(defn- wipe! [test node]
  (with-open [tree (Files/walk (.toPath (path test node "data")) (make-array FileVisitOption 0))]
    (doseq [p (reverse (iterator-seq (.iterator tree)))]
      (Files/delete p))))

(defn- collect! [test node attempt]
  (let [^Process p (:process @attempt)]
    (when (and p (not (.waitFor p stop-ms TimeUnit/MILLISECONDS)))
      (throw (ex-info "The server didn't exit" {:node node, :id (:id @attempt)})))
    ; On Linux the JVM reaps this exact child and uses the shell wait convention
    ; for exit values: 128 + signal for a process killed by a signal.
    (let [status (when p (.exitValue p))]
      (when status (spit (artifact attempt "server.exit") (str status "\n")))
      (retain! attempt {:aside (aside test node), :end (or (:end @attempt) :unexpected)})
      status)))

(defn memlock-diagnostic
  "The specific kv startup refusal at a registration site, not a generic
   ENOMEM, arbitrary occurrence of RLIMIT_MEMLOCK, or a sanitizer report."
  [log]
  (when-not (re-find #"Sanitizer|runtime error" log)
    (some #(when (re-matches #"kv \d+: failed: (?:the engine's payload pool|the replica and its log's buffers): no more memory can be locked\. RLIMIT_MEMLOCK \(ulimit -l\) is \d+ KiB, for all processes of this user together" %)
             %)
          (str/split-lines log))))

(defn- process! [test node kind ^File directory ^File data]
  ; nsenter only enters the network namespace. It execs kv in this same PID
  ; namespace, so the PID we signal and the child we reap are the same process.
  (let [command (if (= :new kind) "serve" "recover")
        args (into (vec (nodes/enter node)) (map str)
                   (nodes/server-command test node command (.getPath data)))
        builder (doto (ProcessBuilder. ^java.util.List args)
                  (.directory directory)
                  (.redirectInput (io/file "/dev/null"))
                  (.redirectOutput ProcessBuilder$Redirect/DISCARD)
                  (.redirectError (io/file directory "server.log")))]
    (.putAll (.environment builder) client/environment)
    (.start builder)))

(defn- launch! [control test node kind emptied-at]
  (let [id (if-let [old (current control node)] (inc (:id @old)) 0)
        directory (path test node "attempts" (str id))
        data (path test node "data")
        attempt (atom {:id id, :kind kind, :directory directory, :offset 0})]
    (io/make-parents directory)
    (when-not (and (.mkdir directory) (or (.isDirectory data) (.mkdir data)))
      (throw (ex-info "Couldn't make fresh launch evidence and data directories" {:node node, :id id})))
    (swap! control assoc-in [:nodes node] attempt)
    (retain! attempt (cond-> {}
                       (not= kind :new) (assoc :started (util/relative-time-nanos))
                       emptied-at (assoc :emptied-at emptied-at)))
    (let [^Process p (process! test node kind directory data)]
      (swap! attempt assoc :process p)
      (spit (artifact attempt "server.pid") (str (.pid p) "\n")))
    attempt))

(defn- await-launch! [test node attempt]
  (let [deadline (+ (System/nanoTime) (* launch-ms 1000000))]
    (loop []
      (if-not (live-state attempt)
        (collect! test node attempt)
        (do
          (scan! test node attempt)
          (cond
            (and (:startup? @attempt) (live-state attempt))
            (do (retain! attempt {:launched? true}) nil)

            (<= deadline (System/nanoTime))
            (throw (ex-info "The server didn't report startup" {:node node, :id (:id @attempt)}))

            :else (do (Thread/sleep 20) (recur))))))))

(defn- start-error [node attempt status]
  (ex-info (str "The server of " node " didn't start (" status "):\n"
                (slurp (artifact attempt "server.log")))
           {:node node, :id (:id @attempt), :status status}))

(defn found! [control test node]
  (locking control
    (let [attempt (launch! control test node :new nil)]
      (when-let [status (await-launch! test node attempt)]
        (throw (start-error node attempt status))))))

(defn startup-exit [control node]
  (let [attempt (current control node)
        ^Process p (:process @attempt)]
    (when (and p (not (.isAlive p)))
      {:status (.exitValue p), :log (artifact attempt "server.log")})))

(defn- unexpected [node attempt]
  (ex-info "The server isn't running and wasn't killed by the nemesis"
           {:node node, :id (:id @attempt), :end (:end @attempt)}))

(defn- running-state! [node attempt]
  (if (= :kill (:end @attempt))
    nil
    (or (and (:launched? @attempt) (live-state attempt))
        (throw (unexpected node attempt)))))

(defn- deliver-signal! [signal attempt]
  (when (live-state attempt)
    (let [^ProcessHandle child (.toHandle ^Process (:process @attempt))]
      (case signal
        :kill (.destroyForcibly child)
        :term (.destroy child)))))

(defn- role [control test node state]
  (let [{:keys [view primary] :as target} (:latest @(current control node))
        others (map #(-> (current control %) deref :latest) (remove #{node} (:nodes test)))]
    (if (and (not (#{\T \t} state)) (= "normal" (:state target))
             (some #{primary} (map nodes/replica-id (:nodes test)))
             (every? #(and (:view %) (<= (:view %) view)
                           (or (< (:view %) view) (= (:primary %) primary))) others))
      (if (= primary (nodes/replica-id node)) :primary :backup)
      :unknown)))

(defn- require-complete-group! [control]
  (when (:incomplete-group? @control)
    (throw (ex-info "A group SIGKILL is incomplete" {}))))

(defn- signal-kill! [attempt node role]
  (let [at (util/relative-time-nanos)]
    (when (deliver-signal! :kill attempt)
      {:node node, :id (:id @attempt), :at at, :role role})))

(defn kill-one! [control test]
  (locking control
    (require-complete-group! control)
    (observe! control test)
    (let [{:keys [turn retry-target last-killed re-killed?]} @control
          members (:nodes test)
          preferred (nth members (mod turn (count members)))
          node (if (and retry-target (not (:normal @(current control retry-target))))
                 retry-target preferred)
          attempt (current control node)
          state (running-state! node attempt)
          peers (when-not (durable? test)
                  (filterv (fn [peer]
                             (let [a (current control peer)]
                               (not (and (running-state! peer a)
                                         (or (= :new (:kind @a)) (:normal @a))))))
                           (remove #{node} members)))]
      (swap! control dissoc :retry-target)
      (cond
        (not state) {:result :refused, :node node, :reason :already-down}
        (seq peers) (do
                      ; Re-kill the previous target at most once per turn.
                      ; Continually resetting a slow recovery would starve
                      ; the next target even if we gave it more attempts.
                      (when (and (not re-killed?) (= peers [last-killed])
                                 (not= :kill (:end @(current control last-killed))))
                        (swap! control assoc :retry-target last-killed))
                      {:result :refused, :node node, :reason :peers-ineligible, :peers peers})
        :else (let [kill (or (signal-kill! attempt node (role control test node state))
                             (throw (ex-info "Couldn't deliver SIGKILL" {:node node, :id (:id @attempt)})))]
                (retain! attempt {:at (:at kill), :end :kill})
                (swap! control assoc :last-killed node)
                (if (= node preferred)
                  (swap! control #(-> % (update :turn inc) (dissoc :re-killed?)))
                  (swap! control assoc :re-killed? true))
                (assoc kill :result :killed))))))

(defn- confirm-kill! [test node attempt]
  (when-not (= 137 (collect! test node attempt))
    (throw (ex-info "A commanded SIGKILL didn't produce a SIGKILL exit" {:node node, :id (:id @attempt)}))))

(defn- kill-group! [control test]
  (locking control
    (when-not (durable? test)
      (throw (ex-info "A group SIGKILL requires durable mode" {})))
    (require-complete-group! control)
    (observe! control test)
    (let [live (vec (for [node (:nodes test)
                          :let [attempt (current control node)
                                state (running-state! node attempt)]
                          :when state]
                      [node attempt (role control test node state)]))
          whole? (and (= 3 (count live)) (not (:pair-next? @control)))]
      (if (< (count live) 2)
        {:result :refused, :reason :not-enough-live}
        (let [targets (vec (take (if whole? 3 2) (random/shuffle live)))]
          ; The interpreter may continue after an exception. Do not let a
          ; partial group launch replacements, even during final repair.
          (swap! control assoc :incomplete-group? true)
          (let [kills (mapv (fn [[node attempt role]] (signal-kill! attempt node role)) targets)
                sent (keep identity kills)]
            ; Issue all signals before waiting for any exit.
            (doseq [{:keys [node at]} sent]
              (retain! (current control node) {:at at, :end :kill, :whole? whole?}))
            (let [statuses (mapv (fn [{:keys [node]}] (collect! test node (current control node))) sent)]
              (when-not (and (= (count targets) (count sent)) (every? #{137} statuses))
                (throw (ex-info "Couldn't confirm the group's SIGKILL exits"
                                {:kills kills, :statuses statuses}))))
            (swap! control assoc :incomplete-group? false, :pair-next? whole?)
            {:result :killed-group, :kills kills}))))))

(defn- down-nodes! [control test]
  (require-complete-group! control)
  (let [down (filterv #(not (running-state! % (current control %))) (:nodes test))]
    (if (durable? test)
      ; The group signal order was shuffled. Return members in that order.
      (sort-by #(:at @(current control %)) down)
      (if (<= (count down) 1)
        down
        (throw (ex-info "More than one server is down" {:nodes down}))))))

(defn- empty-eligible? [control test node]
  (observe! control test)
  (every? (fn [peer]
            (let [attempt (current control peer)]
              (and (running-state! peer attempt) (:normal @attempt))))
          (remove #{node} (:nodes test))))

(defn- stagger-whole-returns! [control test]
  (let [after (+ (util/relative-time-nanos) (random/long 250000000 750000000))]
    (doseq [node (down-nodes! control test)
            :let [attempt (current control node)]
            :when (:whole? @attempt)]
      (swap! attempt assoc :restart-after after))))

(defn- restart! [control test node]
  (let [old (current control node)
        want (:next-kind @control)
        whole? (:whole? @old)
        durable (durable? test)
        earliest (max (+ (:at @old) minimum-down-ns) (:restart-after @old 0))]
    (loop []
      (let [remaining (- earliest (util/relative-time-nanos))]
        (when (pos? remaining)
          (util/sleep (/ remaining 1000000.0))
          (recur))))
    (confirm-kill! test node old)
    (let [kind (if (or whole? (and durable (= :empty want) (not (empty-eligible? control test node))))
                 :kept
                 want)
          emptied-at (when (= :empty kind)
                       (let [at (when durable (util/relative-time-nanos))]
                         (wipe! test node)
                         at))]
      (loop [left retries, at emptied-at]
        (let [attempt (launch! control test node kind at)]
          (if-let [status (await-launch! test node attempt)]
            (if-let [diagnostic (when (and (pos? left) (= 1 status) (not (:startup? @attempt)))
                                  (memlock-diagnostic (slurp (artifact attempt "server.log"))))]
              (do (retain! attempt {:end :memlock-retry, :diagnostic diagnostic})
                  (Thread/sleep 250)
                  (recur (dec left) nil))
              (throw (start-error node attempt status)))
            (do ; A forced kept return or fallback does not spend the turn.
                (when (and (not whole?) (= want kind))
                  (swap! control assoc :next-kind (if (= :kept kind) :empty :kept)))
                (when whole? (stagger-whole-returns! control test))
                {:node node, :id (:id @attempt), :kind kind})))))))

(defn restart-one! [control test]
  (locking control
    (if-let [node (first (down-nodes! control test))]
      (assoc (restart! control test node) :result :started)
      {:result :noop, :reason :none-down})))

(defn final-start! [control test]
  (locking control
    (let [starts (mapv #(restart! control test %) (down-nodes! control test))]
      (when (seq (down-nodes! control test))
        (throw (ex-info "A server is still down after final start" {})))
      {:result :all-started, :starts starts})))

(defn pause-or-resume! [control node signal]
  (locking control
    (let [attempt (current control node)]
      (if (running-state! node attempt)
        (do (c/exec :kill (if (= :pause signal) "-STOP" "-CONT") (.pid ^Process (:process @attempt)))
            (if (= :pause signal) :paused :resumed))
        :down))))

(defrecord CrashFault [control observer durability]
  nemesis/Reflection
  (fs [_] (cond-> #{:kill-one :restart-one :restart-all}
            (= :durable durability) (conj :kill-group)))

  nemesis/Nemesis
  (setup! [this test]
    (let [done (promise)
          ; A future inherits the same Jepsen relative clock as this setup.
          worker (future
                   (loop []
                     (when-not (deref done 50 false)
                       (when (or (observe! control test) (durable? test))
                         (recur)))))]
      (assoc this :observer {:done done, :worker worker})))

  (invoke! [_ test op]
    (assoc op :value (case (:f op)
                       :kill-one    (kill-one! control test)
                       :kill-group  (kill-group! control test)
                       :restart-one (restart-one! control test)
                       :restart-all (final-start! control test))))

  (teardown! [_ _]
    (when-let [{:keys [done worker]} observer]
      (deliver done true)
      @worker)))

(defn- durable-generator [interval]
  (let [gap (long (* 1e9 (/ interval 8)))
        ; The first crash operation is always a group kill; neither of the
        ; other fault packages kills a process. Give clients time to write.
        ; Three restart slots after each group also cover a whole-group return.
        cycle-fs [:kill-group :restart-one :restart-one :restart-one
                  :kill-one :restart-one :kill-one :restart-one]]
    (gen/phases
      (gen/sleep (/ interval 4))
      (gen/stagger-nanos #(random/long gap (* 2 gap))
                         (cycle (map #(hash-map :type :info, :f %) cycle-fs))))))

(defn package [control interval durability]
  {:nemesis (->CrashFault control nil durability)
   :generator (if (= :durable durability)
                (durable-generator interval)
                ; In a 60 s kill-only run this gives six target turns at the
                ; default interval: refusals leave a later turn.
                (gen/delay (/ interval 2)
                           (cycle [{:type :info, :f :kill-one}
                                   {:type :info, :f :restart-one}])))
   :final-generator [{:type :info, :f :restart-all}]})

(defn stop! [control test node]
  ; The nemesis and its observer have stopped. Jepsen stops nodes in parallel.
  (when-let [attempt (current control node)]
    (when-not (:cleaned? @attempt)
      (when-let [state (and (not (:end @attempt)) (live-state attempt))]
        (when (#{\T \t} state)
          (try
            (c/exec :kill "-CONT" (.pid ^Process (:process @attempt)))
            (catch clojure.lang.ExceptionInfo e
              (warn e "Couldn't resume" node "for teardown"))))
        (when (deliver-signal! :term attempt)
          (retain! attempt {:end :term}))
        (when (and (not (.waitFor ^Process (:process @attempt) stop-ms TimeUnit/MILLISECONDS))
                   (deliver-signal! :kill attempt))
          ; This fallback is not the nemesis kill, nor a successful TERM end.
          (retain! attempt {:end :unexpected})))
      (collect! test node attempt)
      (wipe! test node)
      (swap! attempt assoc :cleaned? true))))
