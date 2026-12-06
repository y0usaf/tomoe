;;; The rail's readings as a bar in the DOM design system: workspace pills, the
;;; focused title, the clock and four gauges, laid out and styled by CSS. The
;;; kit draws every part; the sheet below only places them.

(in-package #:tomoe-user)

(define-stylesheet +dom-bar-sheet+ :dom-bar :layer "bar"
  "bar.rail { margin: 10px 14px 0; min-height: 44px; padding: 0 var(--space-3); }"
  "bar.rail > row { flex: 1 1 0; gap: var(--space-4); }"
  "bar.rail > .end { justify-content: flex-end; }"
  "bar.rail .title { color: var(--t1); font-weight: 500; max-width: 520px; }"
  ".clock { align-items: center; gap: 0; }"
  ".clock > .time { font-size: var(--fs-l); font-weight: 600; color: var(--t1); }"
  ".gauge { width: 72px; }")

(defun dom-bar--percent (part whole)
  (if (and (realp part) (realp whole) (plusp whole)) (* 100 (/ part whole)) 0))

(defun dom-bar--tree (wm title readings unread)
  (kit-bar :class "rail"
    (el "row"
        (loop for workspace in (getf wm :workspaces)
              for id = (getf workspace :id)
              collect (kit-pill id :key id :active (eql id (getf wm :active))
                                   :tone (when (plusp (getf workspace :urgent 0)) :err)
                                   :on-click (intern (format nil "TAG-~D" id) :keyword)))
        (kit-rule)
        (el "label" :class "title clip" title))
    (el "col" :class "clock"
        (el "label" :class "time mono" (clock-text "%H:%M"))
        (el "label" :class "caps muted" (clock-text "%a %d %b")))
    (el "row" :class "end"
        (loop for (label value tone) in readings
              collect (kit-gauge label value :key label :tone tone :size :s))
        (when (plusp unread) (kit-badge unread :tone :err)))))

(define-extension "dom-bar" (:reads (:windows :focus :data :system :services) :state nil)
    (snapshot state event)
  (declare (ignore event))
  (let* ((system (context snapshot :system))
         (focus (context snapshot :focus))
         (window (find focus (context snapshot :windows) :key (lambda (w) (getf w :id))))
         (gpu (first (getf system :gpus)))
         (busy (- (getf system :cpu-total 0) (getf state :total 0)))
         (cpu (dom-bar--percent (- busy (- (getf system :cpu-idle 0) (getf state :idle 0))) busy))
         (notes (getf (service-state snapshot :notifications) :notifications)))
    (values (list :total (getf system :cpu-total 0) :idle (getf system :cpu-idle 0))
            (list +dom-bar-sheet+
                  (interval :dom-bar-clock :minute)
                  (shell-surface :dom-bar
                    (dom-bar--tree (state-value snapshot :wm-state)
                                   (or (getf window :title) (getf window :app-id) "")
                                   (list (list "cpu" cpu (when (> cpu 85) :warn))
                                         (list "mem" (- 100 (dom-bar--percent (getf system :memory-available)
                                                                              (getf system :memory-total))))
                                         (list "gpu" (getf gpu :busy 0))
                                         (list "vrm" (dom-bar--percent (getf gpu :vram-used)
                                                                       (getf gpu :vram-total))))
                                   (length notes))
                    :anchors '(:top :left :right) :exclusive-zone 54 :background "#00000000"))
            nil)))
