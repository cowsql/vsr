(ns vsr.kv.db-test
  "The process controls signal only the recorded server. Passive peer samples
   have their own lifetime and evidence. A command recorder stands in for the
   server and its supervisor; the sampler uses loopback sockets or fixture
   commands instead of namespaces."
  (:require [clojure.java.io :as io]
            [clojure.string :as str]
            [clojure.test :refer [deftest is]]
            [jepsen [control :as c]
                    [db :as db]
                    [store :as store]]
            [vsr.kv.db :as servers]
            [vsr.kv.nodes :as nodes])
  (:import (java.io File)
           (java.net InetSocketAddress ServerSocket Socket StandardProtocolFamily)
           (java.nio.channels ServerSocketChannel SocketChannel)
           (java.nio.file Files)
           (java.nio.file.attribute FileAttribute)))

(defn- with-store [f]
  (let [directory (.toFile (Files/createTempDirectory
                             "vsr-server" (make-array FileAttribute 0)))]
    (try
      (with-redefs [store/base-dir (.getPath directory)]
        (let [test {:name "signal-test" :start-time "now"}
              path #(store/path! test "n2" %)]
          (f test path)))
      (finally
        (run! io/delete-file (reverse (file-seq ^File directory)))))))

(defn- with-server [f]
  (with-store
    (fn [test path]
      (.mkdir (path "data"))
      (spit (path "server.pid") "42\n")
      (f test path))))

(deftest pause-and-resume-signal-the-server
  (with-server
    (fn [test _]
      (let [server (servers/servers)
            calls (atom [])]
        (with-redefs [c/exec (fn [& args] (swap! calls conj args))]
          (db/pause! server test "n2")
          (db/resume! server test "n2")
          (is (= [[:kill "-STOP" 42] [:kill "-CONT" 42]] @calls)))))))

(deftest a-failed-signal-is-not-a-successful-fault-operation
  (with-server
    (fn [test _]
      (let [server (servers/servers)]
        (with-redefs [c/exec (fn [& _] (throw (ex-info "kill failed" {})))]
          (is (thrown-with-msg? clojure.lang.ExceptionInfo #"kill failed"
                                (db/pause! server test "n2")))
          (is (thrown-with-msg? clojure.lang.ExceptionInfo #"kill failed"
                                (db/resume! server test "n2"))))))))

(deftest teardown-resumes-a-paused-server-before-term
  (with-server
    (fn [test path]
      (let [calls (atom [])
            stopped? (atom true)]
        (with-redefs [servers/stop-ms 0
                      c/exec (fn [& args]
                               (swap! calls conj args)
                               (case (vec (take 2 args))
                                 [:kill "-CONT"] (reset! stopped? false)
                                 [:kill "-TERM"] (when-not @stopped?
                                                    (spit (path "server.exit") "0\n"))
                                 [:kill "-KILL"] (spit (path "server.exit") "137\n")
                                 nil))]
          (db/teardown! (servers/servers) test "n2")
          (is (= [[:kill "-CONT" 42] [:kill "-TERM" 42]]
                 (filter #(= :kill (first %)) @calls)))
          (is (= 0 (servers/exit-status test "n2")))
          (is (not (servers/ended-early? test "n2"))))))))

(deftest an-exit-observed-between-cont-and-term-is-early
  (with-server
    (fn [test path]
      (let [signals (atom [])]
        (with-redefs [servers/stop-ms 0
                      c/exec (fn [command signal & _]
                               (when (= :kill command)
                                 (swap! signals conj signal)
                                 (when (= "-CONT" signal)
                                   (spit (path "server.exit") "0\n"))))]
          (db/teardown! (servers/servers) test "n2")
          (is (= ["-CONT"] @signals))
          (is (= 0 (servers/exit-status test "n2")))
          (is (servers/ended-early? test "n2")))))))

(defn- await-log [^File log ready?]
  (let [deadline (+ (System/nanoTime) 6000000000)]
    (loop []
      (let [text (if (.exists log) (slurp log) "")]
        (if (or (ready? text) (<= deadline (System/nanoTime)))
          text
          (do (Thread/sleep 10) (recur)))))))

(defn- with-startup [faults f]
  (with-store
    (fn [test path]
      (let [server (servers/servers)
            test (assoc test :faults faults)
            calls (atom [])]
        (with-redefs-fn {#'servers/await-group! (fn [& _])}
          #(with-redefs [servers/stop-ms 0
                         c/exec (fn [& args]
                                  (swap! calls conj args)
                                  (cond
                                    (= :sh (first args))
                                    (spit (path "server.pid") "42\n")
                                    (= [:kill "-TERM"] (vec (take 2 args)))
                                    (spit (path "server.exit") "0\n")))]
             (try
               (f server test path calls)
               (finally
                 ; The fixture leaves the data dir in place; stop only if needed.
                 (when (and (.exists (path "server.pid"))
                            (not (.exists (path "server.exit"))))
                   (db/teardown! server test "n2"))))))))))

(deftest non-crash-launcher-uses-the-fixed-run-mode
  (doseq [[mode expected] [[nil ["serve" 2]]
                          [:replicated ["serve" 2]]
                          [:durable ["serve" "--durable" 2]]]]
    (with-startup #{}
      (fn [server test _ calls]
        (db/setup! server (cond-> (assoc test :kv "kv-fixture")
                            mode (assoc :durability mode)) "n2")
        (let [argv (drop-while #(not= "kv-fixture" %) (first @calls))]
          (is (= expected (take (count expected) (rest argv)))))))))

(deftest no-sampler-without-faults
  (with-startup #{}
    (fn [server test path _]
      (with-redefs [nodes/enter (fn [_] ["/bin/true"])]
        (db/setup! server test "n2")
        (db/teardown! server test "n2")
        (is (not (.exists (path "peer-sockets.log"))))))))

(deftest initial-teardown-does-not-start-or-disable-sampling
  (with-startup #{:pause}
    (fn [server test path calls]
      (with-redefs [nodes/enter (fn [_] ["/bin/true"])]
        (db/teardown! server test "n2")
        (is (empty? @calls))
        (is (not (.exists (path "peer-sockets.log"))))
        (db/setup! server test "n2")
        (let [log (path "peer-sockets.log")
              sample (await-log log #(re-find #"status=ok" %))]
          (is (re-find #"begin epoch-ms=\d+ ---\n\s*--- sample end epoch-ms=\d+ status=ok" sample)))
        (db/teardown! server test "n2")
        (is (re-find #"sampler stopped" (await-log (path "peer-sockets.log") (constantly true))))))))

(defn- listen [ip]
  (doto (.socket (ServerSocketChannel/open StandardProtocolFamily/INET))
    (.bind (InetSocketAddress. ^String ip 0))
    (.setSoTimeout 2000)))

(defn- dial [source ^ServerSocket listener]
  (doto (.socket (SocketChannel/open StandardProtocolFamily/INET))
    (.bind (InetSocketAddress. ^String source 0))
    (.connect (.getLocalSocketAddress listener) 2000)
    (.setKeepAlive true)))

(defn- endpoints [^Socket socket]
  (str (.getHostAddress (.getLocalAddress socket)) ":" (.getLocalPort socket)
       " " (.getHostAddress (.getInetAddress socket)) ":" (.getPort socket)))

(deftest fault-snapshots-show-both-peer-orientations-only
  (with-startup #{:partition}
    (fn [server test path _]
      (let [[n1 n2 n3 outer] ["127.0.0.1" "127.0.0.2" "127.0.0.3" "127.0.0.4"]]
        (with-open [local (listen n2), remote (listen n3), clients (listen n2)
                    incoming (dial n1 local), accepted (.accept local)
                    outgoing (dial n2 remote), remote-accepted (.accept remote)
                    client (dial outer clients), client-accepted (.accept clients)
                    ; Neither the port nor the peer IP qualifies a socket on its own.
                    outsider (dial outer local), outsider-accepted (.accept local)
                    peer-client (dial n1 clients), peer-client-accepted (.accept clients)]
          (.setKeepAlive accepted true)
          (with-redefs [nodes/addresses {"n1" n1, "n2" n2, "n3" n3}
                        nodes/peer-address {"n1" (str n1 ":7000")
                                            "n2" (str n2 ":" (.getLocalPort local))
                                            "n3" (str n3 ":" (.getLocalPort remote))}
                        nodes/enter (constantly [])]
            (let [before (System/currentTimeMillis)]
              (db/setup! server test "n2")
              (let [log (path "peer-sockets.log")
                    text (await-log log #(<= 2 (count (re-seq #"status=ok" %))))
                    samples (re-seq #"(?s)--- sample begin epoch-ms=(\d+) ---\n(.*?)--- sample end epoch-ms=(\d+) status=ok ---" text)]
                (is (<= 2 (count samples)) text)
                (doseq [[i [_ begin body end]] (map-indexed vector samples)]
                  (is (<= before (parse-long begin) (parse-long end) (System/currentTimeMillis)))
                  (let [lines (filter #(re-find #"^[A-Z-]+\s+\d+\s+\d+\s" %) (str/split-lines body))]
                    (is (= 2 (count lines)) body)
                    (doseq [socket [accepted outgoing]]
                      (let [line (some #(when (str/includes? (str/replace % #" +" " ") (endpoints socket)) %) lines)]
                        (is (some? line) body)
                        (when line
                          (is (re-find #"ESTAB\s+\d+\s+\d+" line))
                          (is (re-find #"timer:\(keepalive," line))
                          (is (re-find #"\bino:\d+\s+sk:[0-9a-f]+" line))
                          (is (re-find #"\brto:\d+" line))
                          ; ss can omit zero-valued ages in the first sample.
                          (when (pos? i)
                            (is (re-find #"\blastrcv:\d+" line)))))))))
              (db/teardown! server test "n2"))))))))

(deftest partial-startup-preserves-evidence-and-stops-sampling
  (with-startup #{:partition}
    (fn [server test path calls]
      (with-redefs [nodes/enter (fn [_] ["sh" "-c" "echo partial-output; echo broken >&2; exit 9"])
                    c/exec (fn [& args]
                             (swap! calls conj args)
                             (when (= :sh (first args))
                               (await-log (path "peer-sockets.log") #(re-find #"status=exit-9" %))
                               (throw (ex-info "server launch failed" {}))))]
        (is (thrown-with-msg? clojure.lang.ExceptionInfo #"server launch failed"
                              (db/setup! server test "n2")))
        (let [text (await-log (path "peer-sockets.log") (constantly true))]
          (is (re-find #"(?s)begin epoch-ms=\d+.*partial-output.*broken.*end epoch-ms=\d+ status=exit-9" text))
          (is (re-find #"sampler stopped" text)))
        (db/teardown! server test "n2")
        (is (empty? (filter #(= :kill (first %)) @calls)))
        (is (not (.exists (path "server.exit"))))))))

(deftest hung-sample-does-not-interfere-with-server-signals
  (with-startup #{:pause}
    (fn [server test path calls]
      (with-redefs [nodes/enter (fn [_] ["sh" "-c" "echo fixture-pid=$$; exec sleep 30"])]
        (db/setup! server test "n2")
        (let [log (path "peer-sockets.log")
              started (await-log log #(re-find #"fixture-pid=\d+" %))
              pid (some-> (re-find #"fixture-pid=(\d+)" started) second parse-long)]
          (db/pause! server test "n2")
          (db/teardown! server test "n2")
          (is (= [[:kill "-STOP" 42] [:kill "-CONT" 42] [:kill "-TERM" 42]]
                 (filter #(= :kill (first %)) @calls)))
          (is (= 0 (servers/exit-status test "n2")))
          (is (some? pid) started)
          (when pid
            (is (.isEmpty (java.lang.ProcessHandle/of pid))))
          (is (re-find #"(?s)fixture-pid=\d+.*status=timeout.*sampler stopped"
                       (await-log log (constantly true)))))))))
