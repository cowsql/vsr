(ns vsr.kv.client
  "A Jepsen client is one `kv client` process: a transaction goes to its stdin
  as a line, and the answer comes back as a line. All of the protocol is in that
  program (decisions/c-client-under-jepsen)."
  (:require [clojure.java.process :as process]
            [clojure.string :as str]
            [clojure.tools.logging :refer [warn]]
            [jepsen [client :as client]
                    [store :as store]]
            [vsr.kv.nodes :as nodes])
  (:import (java.io BufferedReader IOException Writer)
           (java.util.concurrent TimeUnit)))

(def environment
  "What every `kv` process gets, whatever of the caller's came through."
  {"ASAN_OPTIONS"  "detect_leaks=1"
   "UBSAN_OPTIONS" "print_stacktrace=1"})

(def silence-ms
  "`kv client` gives up after 5 s and says so. One that says nothing for this
  long is broken."
  10000)

;; ---------------------------------------------------------------------------
;; The text of a transaction: examples/README.md, "Transactions"
;; ---------------------------------------------------------------------------

(defn- operation->text [[f k v]]
  (case f
    :append (str "append " k " " v)
    :r      (str "get " k)))

(defn transaction->line [transaction]
  (str/join "; " (map operation->text transaction)))

(defn- complete-operation
  "The operation with what `text`, its part of the result, says it read. A key
  that nobody appended to reads as [], which is the initial state for Elle."
  [[f k _ :as operation] text]
  (let [asked (operation->text operation)
        [head & integers] (if (= f :r)
                            (let [[get-word key & integers]
                                  (str/split text #" " -1)]
                              (cons (str get-word " " key) integers))
                            [text])]
    (when-not (= asked head)
      (throw (ex-info "The answer is to another operation"
                      {:asked asked, :answer text})))
    (if (= f :r)
      [:r k (mapv #(Long/parseLong %) integers)]
      operation)))

(defn- complete-transaction [transaction result]
  (let [texts (str/split result #"; " -1)]
    (when-not (= (count transaction) (count texts))
      (throw (ex-info "The answer is to another transaction"
                      {:asked transaction, :answer result})))
    (mapv complete-operation transaction texts)))

(defn complete
  "The completion of an invocation by a line of `kv client`."
  [op line]
  (let [[word details] (str/split line #" " 2)]
    (case word
      "ok"   (assoc op
                    :type  :ok
                    :value (complete-transaction (:value op) (str details)))
      "fail" (assoc op :type :fail, :error details)
      "info" (assoc op :type :info, :error details)
      (throw (ex-info "No answer of `kv client`" {:line line})))))

;; ---------------------------------------------------------------------------
;; The process
;; ---------------------------------------------------------------------------

(defn ask!
  "Returns the answer to a line, or :ended or :silent without one."
  [{:keys [^Writer in ^BufferedReader out]} ^String line]
  (try
    (.write in (str line "\n"))
    (.flush in)
    (let [answer (deref (future (try (.readLine out)
                                     (catch IOException _ nil)))
                        silence-ms :silent)]
      (if (nil? answer) :ended answer))
    (catch IOException _ :ended)))

(defrecord Client [started ^Process process in out]
  client/Client
  (open! [this test node]
    (let [log (store/path! test "clients" (str (swap! started inc) ".log"))
          ; Its own node first, so that clients begin at different servers.
          servers (sort-by #(not= node %) nodes/names)
          process (apply process/start
                         {:err (process/to-file log), :env environment}
                         (:kv test) "client"
                         (map nodes/client-address servers))]
      (assoc this
             :process process
             :in      (.outputWriter ^Process process)
             :out     (.inputReader ^Process process))))

  (setup! [_ _])

  (invoke! [this _ op]
    (let [answer (ask! this (transaction->line (:value op)))]
      (if (keyword? answer)
        (assoc op :type :info, :error answer)
        (complete op answer))))

  (teardown! [_ _])

  ; A server has 16 places for clients, and one is free once its client is gone.
  (close! [_ _]
    (try (.close ^Writer in)
         (catch IOException _)) ; It has ended already.
    (when-not (.waitFor process silence-ms TimeUnit/MILLISECONDS)
      (warn "A client doesn't end at the end of its input: killed")
      (.waitFor (.destroyForcibly process)))
    (.close ^BufferedReader out)))

(defn client []
  (map->Client {:started (atom 0)}))
