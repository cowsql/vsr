(ns vsr.kv.checker-test
  "The checker of a run bites: it gets written histories and written ends of
  servers. Each that it must refuse is the valid run with one defect."
  (:require [clojure.java.io :as io]
            [clojure.test :refer [deftest is testing]]
            [jepsen [checker :as checker]
                    [history :as h]
                    [store :as store]]
            [vsr.kv :as kv]
            [vsr.kv.client :as client])
  (:import (java.io File)
           (java.nio.file Files)
           (java.nio.file.attribute FileAttribute)))

(def good-history
  "Each transaction with the line that answers it. One ends before the next
  begins, and each process has its own."
  [[0 [[:r 1 nil]]                  "ok get 1"] ; Of an absent key: empty.
   [0 [[:append 1 1]]               "ok append 1 1"]
   [2 [[:r 1 nil]]                  "ok get 1 1"]
   [1 [[:append 1 2] [:append 2 1]] "ok append 1 2; append 2 1"]
   [2 [[:r 1 nil] [:r 2 nil]]       "ok get 1 1 2; get 2 1"]
   [1 [[:append 1 3] [:r 1 nil]]    "ok append 1 3; get 1 1 2 3"]
   [0 [[:r 1 nil]]                  "ok get 1 1 2 3"]])

(defn- answer
  "The good history with another answer to the transaction at an index."
  [index line]
  (assoc-in good-history [index 2] line))

(defn- history [answers]
  (h/history
    (for [[process transaction line] answers
          :let [invocation {:type :invoke, :process process, :f :txn
                            :value transaction}]
          op [invocation (client/complete invocation line)]]
      op)))

(def good-servers
  "The files of a run, as vsr.kv.db and vsr.kv.client leave them."
  (into {"clients/1.log" ""}
        (for [node ["n1" "n2" "n3"]
              [file text] {"server.pid"  "7\n"
                           "server.log"  "kv 1: started\n"
                           "server.exit" "0\n"}]
          [(str node "/" file) text])))

(defn- check
  "The results of a run's own checker."
  [answers files]
  (let [directory (.toFile (Files/createTempDirectory
                             "vsr-kv" (make-array FileAttribute 0)))]
    (try
      (with-redefs [store/base-dir (.getPath directory)]
        (let [options {:kv "kv", :rate 1, :time-limit 1
                       :min-ok (count good-history)}
              test    (assoc (kv/kv-test options) :start-time "now")]
          (doseq [[file text] files]
            (spit (store/path! test file) text))
          (checker/check-safe (:checker test) test (history answers))))
      (finally
        (run! io/delete-file (reverse (file-seq ^File directory)))))))

(defn- refused-by
  "The parts of the check that don't find the run valid."
  [results]
  (set (for [part [:elle :outcomes :servers]
             :when (not (true? (:valid? (part results))))]
         part)))

(deftest a-run-without-a-defect-is-valid
  (let [results (check good-history good-servers)]
    (is (true? (:valid? results)))
    (is (= #{} (refused-by results)))
    (is (= {:ok 7, :fail 0, :info 0}
           (select-keys (:outcomes results) [:ok :fail :info])))))

(deftest elle-refuses
  (doseq [[defect answers anomaly]
          [["a lost append: 2 was read, and then it wasn't there"
            (answer 6 "ok get 1 1 3")
            :incompatible-order]
           ["a doubled append"
            (answer 6 "ok get 1 1 2 3 3")
            :duplicate-elements]
           ["a stale read: empty, after the append had been answered"
            (answer 2 "ok get 1")
            :G-single-item-realtime]]]
    (testing defect
      (let [results (check answers good-servers)]
        (is (false? (:valid? results)))
        (is (= #{:elle} (refused-by results)))
        (is (false? (:valid? (:elle results))))
        (is (contains? (set (:anomaly-types (:elle results))) anomaly))))))

(deftest outcomes-refuse
  (doseq [[defect answers counts]
          [["a :fail"
            (conj good-history [0 [[:append 3 1]] "fail limit"])
            {:ok 7, :fail 1, :info 0}]
           ["an :info"
            (conj good-history [0 [[:append 3 1]] "info timeout"])
            {:ok 7, :fail 0, :info 1}]
           ["too few :ok"
            (pop good-history)
            {:ok 6, :fail 0, :info 0}]]]
    (testing defect
      (let [results (check answers good-servers)]
        (is (false? (:valid? results)))
        (is (= #{:outcomes} (refused-by results)))
        (is (= counts (select-keys (:outcomes results)
                                   [:ok :fail :info])))))))

(deftest servers-refuse
  (doseq [[defect files]
          [["a server that was dead before its SIGTERM"
            (assoc good-servers "n2/server.early" "")]
           ["a server whose end nobody saw"
            (dissoc good-servers "n2/server.exit")]
           ["a status other than 0"
            (assoc good-servers "n2/server.exit" "1\n")]
           ["a sanitizer's report of a server"
            (assoc good-servers "n2/server.log"
                   "kv 2: started\n==7==ERROR: AddressSanitizer: SEGV\n")]
           ["a sanitizer's report of a client"
            (assoc good-servers "clients/1.log"
                   "kv.c:1:2: runtime error: signed integer overflow\n")]]]
    (testing defect
      (let [results (check good-history files)]
        (is (false? (:valid? results)))
        (is (= #{:servers} (refused-by results)))))))
