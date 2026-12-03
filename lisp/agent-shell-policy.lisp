(in-package #:tomoe-user)

(define-extension "agent-shell"
    (:reads (:windows :window-geometry :outputs :layout :data :ui
             :command :ipc :grab)
     :state nil)
    (snapshot state event)
  (agent-shell-update snapshot state event))
