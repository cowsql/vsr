(ns vsr.kv.client-test
  "A transaction becomes a line for `kv client`, and its answer a completion."
  (:require [clojure.test :refer [deftest is]]
            [vsr.kv.client :as client]))

(def transaction [[:append 3 1] [:r 3 nil] [:append 12 -7] [:r 4 nil]])
(def invocation {:type :invoke, :process 0, :f :txn, :value transaction})

(deftest a-line
  (is (= "append 3 1; get 3; append 12 -7; get 4"
         (client/transaction->line transaction))))

(deftest answers
  (is (= (assoc invocation
                :type  :ok
                :value [[:append 3 1] [:r 3 [5 1]] [:append 12 -7] [:r 4 []]])
         (client/complete invocation
                          "ok append 3 1; get 3 5 1; append 12 -7; get 4")))
  (is (= (assoc invocation :type :fail, :error "limit")
         (client/complete invocation "fail limit")))
  (is (= (assoc invocation :type :info, :error "timeout")
         (client/complete invocation "info timeout"))))

(deftest an-answer-to-something-else-is-none
  (doseq [line ["ok append 3 1; get 3 5 1; append 12 -7"
                "ok append 3 1; get 5 5 1; append 12 -7; get 4"
                "ok append 3 2; get 3 5 1; append 12 -7; get 4"
                "ok append 3 1; get 3 x; append 12 -7; get 4"
                "ok"
                ""]]
    (is (thrown? Exception (client/complete invocation line)) line)))
