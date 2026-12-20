(defproject vsr-jepsen "0"
  :description "Jepsen over the key-value service of examples/kv"
  :dependencies [[org.clojure/clojure "1.12.7"]
                 [jepsen "0.3.16"]]
  ; Elle's graphs load AWT, which looks for a display otherwise.
  :jvm-opts ["-Djava.awt.headless=true"])
