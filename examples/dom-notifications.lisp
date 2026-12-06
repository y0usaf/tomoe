;;; Notifications as kit toasts: newest first, urgent ones ringed red, a click
;;; plays the toast's exit and then drops it. The sheet only stacks them.

(in-package #:tomoe-user)

(define-stylesheet +dom-notifications-sheet+ :dom-notifications
  "col.toasts { gap: var(--space-4); padding: 14px; align-items: flex-end; }"
  "col.toasts > toast { width: 348px; }")

(defparameter +dom-notifications-shown+ 5)

(defun dom-notifications--toast (note leaving)
  (let ((id (getf note :id)))
    (kit-toast (let ((summary (getf note :summary)))
                 (if (plusp (length summary)) summary (getf note :app)))
               :key id :app (getf note :app) :body (getf note :body)
               :urgent (getf note :urgent) :leaving (and (member id leaving) t)
               :tone (unless (getf note :urgent) :info)
               :on-click (intern (format nil "DISMISS-~D" id) :keyword))))

(defun dom-notifications--clicked (event)
  (let ((name (and (eq (getf event :type) :ui) (getf event :command))))
    (when (and (stringp name) (>= (length name) 8) (string= "dismiss-" name :end2 8))
      (parse-integer name :start 8))))

(define-extension "dom-notifications" (:reads (:services :ui) :state nil) (snapshot state event)
  (let* ((notes (getf (service-state snapshot :notifications) :notifications))
         (clicked (dom-notifications--clicked event))
         (swept (eq (getf event :name) :dom-notifications-sweep))
         (dismissed (append (getf state :dismissed) (when swept (getf state :leaving))))
         (leaving (append (unless swept (getf state :leaving)) (when clicked (list clicked))))
         (shown (loop for note in (reverse notes)
                      for count from 1 to +dom-notifications-shown+
                      unless (member (getf note :id) dismissed) collect note)))
    (values (list :dismissed (remove-if-not (lambda (id) (find id notes :key (lambda (n) (getf n :id))))
                                            dismissed)
                  :leaving leaving)
            (append (list +dom-notifications-sheet+)
                    (when leaving (list (once :dom-notifications-sweep 200)))
                    (when shown
                      (list (shell-surface :dom-notifications
                              (el "col" :class "toasts"
                                  (mapcar (lambda (note) (dom-notifications--toast note leaving))
                                          shown))
                              :anchors '(:top :right) :margin '(54 0 0 0)
                              :layer :overlay :exclusive-zone 0
                              :background "#00000000"))))
            nil)))
