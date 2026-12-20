(ns vsr.kv.db-test
  "The process controls signal the recorded server, and teardown can end it
  even if the run stopped during a pause. The command recorder stands in for
  a server and its supervisor; no cluster is needed."
  (:require [clojure.java.io :as io]
            [clojure.test :refer [deftest is]]
            [jepsen [control :as c]
                    [db :as db]
                    [store :as store]]
            [vsr.kv.db :as servers])
  (:import (java.io File)
           (java.nio.file Files)
           (java.nio.file.attribute FileAttribute)))

(defn- with-server [f]
  (let [directory (.toFile (Files/createTempDirectory
                             "vsr-server" (make-array FileAttribute 0)))]
    (try
      (with-redefs [store/base-dir (.getPath directory)]
        (let [test {:name "signal-test" :start-time "now"}
              path #(store/path! test "n2" %)]
          (.mkdir (path "data"))
          (spit (path "server.pid") "42\n")
          (f test path)))
      (finally
        (run! io/delete-file (reverse (file-seq ^File directory)))))))

(deftest pause-and-resume-signal-the-server
  (with-server
    (fn [test _]
      (let [server (servers/->Servers)
            calls (atom [])]
        (with-redefs [c/exec (fn [& args] (swap! calls conj args))]
          (db/pause! server test "n2")
          (db/resume! server test "n2")
          (is (= [[:kill "-STOP" 42] [:kill "-CONT" 42]] @calls)))))))

(deftest a-failed-signal-is-not-a-successful-fault-operation
  (with-server
    (fn [test _]
      (let [server (servers/->Servers)]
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
          (db/teardown! (servers/->Servers) test "n2")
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
          (db/teardown! (servers/->Servers) test "n2")
          (is (= ["-CONT"] @signals))
          (is (= 0 (servers/exit-status test "n2")))
          (is (servers/ended-early? test "n2")))))))
