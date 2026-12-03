(defparameter +agent-shell-theme+
  '(:base "#101218" :mantle "#0b0d12" :text "#f2f4ff" :subtext0 "#9aa4bf"
    :accent "#57c8ff" :error "#ff5b6e" :surface1 "#232838")
  "The agent shell colours when no theme is published.")

(defparameter +agent-shell-palette+
  '(("sunny" "#FFB400" "#B46900")
    ("petal" "#FF6FBE" "#A8266E")
    ("dot" "#00B3F0" "#006291")
    ("rill" "#FF5533" "#9A240E"))
  "The four agent coats and tips, in dock order.")

(defparameter +agent-shell-ink+ "#17140F")
(defparameter +agent-shell-dock-width+ 420)
(defparameter +agent-shell-dock-height+ 160)
(defparameter +agent-shell-paddock-width+ 208)
(defparameter +agent-shell-paddock-height+ 60)

(defun agent-shell--rgb (hex)
  (if (and (stringp hex) (>= (length hex) 7) (char= (char hex 0) #\#))
      (list (/ (parse-integer hex :start 1 :end 3 :radix 16) 255d0)
            (/ (parse-integer hex :start 3 :end 5 :radix 16) 255d0)
            (/ (parse-integer hex :start 5 :end 7 :radix 16) 255d0))
      (list 0.34d0 0.78d0 1d0)))

(defun agent-shell--rgba (hex &optional (alpha 1d0))
  (append (agent-shell--rgb hex) (list (float alpha 1d0))))

(defun agent-shell--tint (hex &optional (alpha 208))
  (if (and (stringp hex) (>= (length hex) 7) (char= (char hex 0) #\#))
      (concatenate 'string (subseq hex 0 7) (format nil "~2,'0x" alpha))
      "#00000000"))

(defun agent-shell--now ()
  (coerce (/ (get-internal-real-time) internal-time-units-per-second) 'double-float))

(defparameter +agent-shell-line+ 17)
(defparameter +agent-shell-feed-limit+ 366)

(defun agent-shell--clip (text limit)
  (let ((value (if (stringp text) text "")))
    (if (> (length value) limit)
        (concatenate 'string (subseq value 0 (max 0 (- limit 1))) "…")
        value)))

(defun agent-shell--items (value)
  (if (and (consp value) (eq (first value) :json-array)) (second value) nil))

(defun agent-shell--truth (value)
  (and value (not (eq value +json-false+)) t))

(defun agent-shell--text (object key &optional (default ""))
  (let ((value (and (json-object-p object) (json-get object key))))
    (if (stringp value) value default)))

(defun agent-shell--number (object key &optional (default 0))
  (let ((value (and (json-object-p object) (json-get object key))))
    (if (realp value) value default)))

(defun agent-shell--stalls (agents)
  (loop for (id color tip) in +agent-shell-palette+
        collect (or (find id agents :test #'equal :key (lambda (agent) (getf agent :id)))
                    (list :id id :name id :color color :tip tip :ink +agent-shell-ink+
                          :status "idle" :status-text "" :stream "" :leased-window nil
                          :steps nil :messages nil))))

(defun agent-shell--palette-of (agents)
  (loop for pair in +agent-shell-palette+
        for agent = (find (first pair) agents :test #'equal :key (lambda (item) (getf item :id)))
        when agent collect agent))

(defun agent-shell--default-agents ()
  (loop for (id color tip) in +agent-shell-palette+
        collect (list :id id :name id :color color :tip tip :ink +agent-shell-ink+
                      :status "idle" :status-text "" :stream "" :leased-window nil
                      :steps nil :messages nil)))

(defun agent-shell--step (object)
  (list :id (agent-shell--text object "id")
        :tool (agent-shell--text object "tool")
        :summary (agent-shell--text object "summary")
        :status (agent-shell--text object "status" "done")
        :duration-ms (agent-shell--number object "durationMs" 0)))

(defun agent-shell--steps (value)
  (mapcar #'agent-shell--step (agent-shell--items value)))

(defun agent-shell--message (object)
  (list :role (agent-shell--text object "role" "agent")
        :text (agent-shell--text object "text")
        :ts (agent-shell--number object "ts" 0)
        :steps (agent-shell--steps (and (json-object-p object) (json-get object "steps")))))

(defun agent-shell--lease (object &optional fallback-color fallback-tip)
  (when (json-object-p object)
    (list :id (agent-shell--number object "id" 0)
          :title (agent-shell--text object "title")
          :app-id (agent-shell--text object "appId")
          :offscreen (agent-shell--truth (and (json-object-p object)
                                              (json-get object "offscreen")))
          :color (or fallback-color (theme :accent +agent-shell-theme+))
          :tip (or fallback-tip (theme :subtext0 +agent-shell-theme+)))))

(defun agent-shell--agent (object)
  (let* ((id (agent-shell--text object "id" "default"))
         (pair (find id +agent-shell-palette+ :test #'equal :key (lambda (item) (first item))))
         (color (or (and pair (second pair)) (theme :accent +agent-shell-theme+)))
         (tip (or (and pair (third pair)) (theme :subtext0 +agent-shell-theme+)))
         (lease (and (json-object-p object) (json-get object "leasedWindow"))))
    (list :id id
          :name (agent-shell--text object "name" id)
          :color (let ((value (agent-shell--text object "color"))) (if (plusp (length value)) value color))
          :tip (let ((value (agent-shell--text object "tip"))) (if (plusp (length value)) value tip))
          :ink (let ((value (agent-shell--text object "ink"))) (if (plusp (length value)) value +agent-shell-ink+))
          :status (agent-shell--text object "status" "idle")
          :status-text (agent-shell--text object "statusText")
          :stream (agent-shell--text object "streamText")
          :leased-window (agent-shell--lease lease color tip)
          :steps (agent-shell--steps (and (json-object-p object) (json-get object "steps")))
          :messages (mapcar #'agent-shell--message
                            (agent-shell--items (and (json-object-p object)
                                                     (json-get object "messages")))))))

(defun agent-shell--state (state)
  (let ((state (or state nil)))
    (list :open (getf state :open)
          :active (or (getf state :active) "sunny")
          :listening (getf state :listening)
          :model (or (getf state :model) "")
          :agents (or (getf state :agents) (agent-shell--default-agents))
          :input (or (getf state :input) "")
          :caret (or (getf state :caret) 0)
          :history (getf state :history)
          :history-index (getf state :history-index)
          :scroll (or (getf state :scroll) 0)
          :expanded (getf state :expanded)
          :blink (getf state :blink)
          :seq (or (getf state :seq) 0)
          :cmd (getf state :cmd)
          :dismissed (getf state :dismissed)
          :drag (getf state :drag)
          :dock-x (getf state :dock-x)
          :dock-y (getf state :dock-y)
          :float (getf state :float)
          :execs (getf state :execs)
          :exec-seq (or (getf state :exec-seq) 0)
          :draft (getf state :draft)
          :epoch (getf state :epoch)
          :transient (getf state :transient))))

(defun agent-shell--active-agent (state)
  (let ((agents (getf state :agents)))
    (or (find (getf state :active) agents :test #'equal :key (lambda (item) (getf item :id)))
        (first agents))))

(defun agent-shell--active-index (state)
  (let ((agents (getf state :agents)))
    (or (position (getf (agent-shell--active-agent state) :id) agents
                  :test #'equal :key (lambda (item) (getf item :id)))
        0)))

(defun agent-shell--resolve-active (name agents)
  (if (find name agents :test #'equal :key (lambda (item) (getf item :id)))
      name
      (getf (first agents) :id "sunny")))

(defun agent-shell--sync (state params)
  (unless (json-object-p params) (return-from agent-shell--sync nil))
  (let* ((agents (agent-shell--items (json-get params "agents")))
         (parsed (if agents (mapcar #'agent-shell--agent agents) (agent-shell--default-agents)))
         (models (agent-shell--text params "model")))
    (setf (getf state :agents) parsed
          (getf state :active) (agent-shell--resolve-active
                                (agent-shell--text params "active" (getf state :active))
                                parsed)
          (getf state :listening) (agent-shell--truth (json-get params "listening"))
          (getf state :model) models)
    (let ((scroll (getf state :scroll)))
      (setf (getf state :scroll) (max 0 (min scroll (max 0 (1- (length (getf (agent-shell--active-agent state) :messages))))))))))


(defun agent-shell--insert (state text)
  (let* ((input (getf state :input))
         (caret (max 0 (min (getf state :caret) (length input))))
         (next (concatenate 'string (subseq input 0 caret) text (subseq input caret))))
    (setf (getf state :input) next
          (getf state :caret) (+ caret (length text)))))

(defun agent-shell--backspace (state)
  (let* ((input (getf state :input))
         (caret (max 0 (min (getf state :caret) (length input)))))
    (when (plusp caret)
      (setf (getf state :input) (concatenate 'string (subseq input 0 (1- caret))
                                             (subseq input caret))
            (getf state :caret) (1- caret)))))

(defun agent-shell--delete (state)
  (let* ((input (getf state :input))
         (caret (max 0 (min (getf state :caret) (length input)))))
    (when (< caret (length input))
      (setf (getf state :input) (concatenate 'string (subseq input 0 caret)
                                             (subseq input (1+ caret)))))))

(defun agent-shell--word-left (text caret)
  (let ((index (max 0 (min caret (length text)))))
    (loop while (and (plusp index) (char= (char text (1- index)) #\Space)) do (decf index))
    (loop while (and (plusp index) (not (char= (char text (1- index)) #\Space))) do (decf index))
    index))

(defun agent-shell--word-right (text caret)
  (let ((index (max 0 (min caret (length text))))
        (length (length text)))
    (loop while (and (< index length) (char= (char text index) #\Space)) do (incf index))
    (loop while (and (< index length) (not (char= (char text index) #\Space))) do (incf index))
    index))

(defun agent-shell--kill-to-start (state)
  (let* ((input (getf state :input))
         (caret (max 0 (min (getf state :caret) (length input)))))
    (setf (getf state :input) (subseq input caret)
          (getf state :caret) 0)))

(defun agent-shell--kill-to-end (state)
  (let* ((input (getf state :input))
         (caret (max 0 (min (getf state :caret) (length input)))))
    (setf (getf state :input) (subseq input 0 caret))))

(defun agent-shell--kill-word (state)
  (let* ((input (getf state :input))
         (caret (max 0 (min (getf state :caret) (length input))))
         (start (agent-shell--word-left input caret)))
    (setf (getf state :input) (concatenate 'string (subseq input 0 start)
                                           (subseq input caret))
          (getf state :caret) start)))

(defun agent-shell--send (state command &key prompt listening model)
  (let ((seq (1+ (getf state :seq 0))))
    (setf (getf state :seq) seq
          (getf state :cmd) (list :seq seq
                                  :cmd command
                                  :agent (getf state :active)
                                  :prompt (or prompt "")
                                  :listening listening
                                  :model model))))

(defun agent-shell--submit (state)
  (let ((text (string-trim " " (getf state :input))))
    (when (plusp (length text))
      (setf (getf state :history) (cons text (getf state :history))
            (getf state :history-index) nil
            (getf state :draft) nil
            (getf state :input) ""
            (getf state :caret) 0
            (getf state :scroll) 0
            (getf state :expanded) nil)
      (agent-shell--send state "prompt" :prompt text))))

(defun agent-shell--history-move (state direction)
  (let* ((history (or (getf state :history) nil))
         (count (length history))
         (index (getf state :history-index)))
    (when (plusp count)
      (cond
        ((plusp direction)
         (let ((next (if index (min (1- count) (1+ index)) 0)))
           (when (or (null index) (zerop index))
             (setf (getf state :draft) (getf state :input)))
           (setf (getf state :history-index) next
                 (getf state :input) (nth next history)
                 (getf state :caret) (length (nth next history)))))
        (index
         (if (zerop index)
             (setf (getf state :history-index) nil
                   (getf state :input) (or (getf state :draft) "")
                   (getf state :caret) (length (or (getf state :draft) "")))
             (let ((next (1- index)))
               (setf (getf state :history-index) next
                     (getf state :input) (nth next history)
                     (getf state :caret) (length (nth next history))))))))))

(defun agent-shell--paste (state)
  (let* ((seq (1+ (getf state :exec-seq 0)))
         (name (intern (format nil "AGENT-PASTE-~D" seq) :keyword)))
    (setf (getf state :exec-seq) seq
          (getf state :execs) (cons (list :name name) (getf state :execs)))))

(defun agent-shell--exec-event (state event)
  (let* ((name (getf event :name))
         (entry (find name (getf state :execs) :key (lambda (item) (getf item :name)))))
    (when entry
      (setf (getf state :execs) (remove entry (getf state :execs)))
      (let ((output (getf event :output)))
        (when (and (stringp output) (plusp (length output))
                   (equal (getf event :status) :done))
          (agent-shell--insert state output))))
    entry))

(defun agent-shell--key (state event)
  (let* ((keysym (or (getf event :keysym) ""))
         (utf8 (or (getf event :utf8) ""))
         (mods (or (getf event :modifiers) 0))
         (ctrl (logtest 4 mods))
         (alt (logtest 8 mods))
         (shift (logtest 1 mods))
         (input (getf state :input))
         (caret (max 0 (min (getf state :caret) (length input))))
         (agents (agent-shell--stalls (getf state :agents)))
         (count (max 1 (length agents)))
         (at (or (position (getf (agent-shell--active-agent state) :id) agents
                           :test #'equal :key (lambda (agent) (getf agent :id)))
                 0))
         (digit (and (plusp (length keysym)) (find (char keysym 0) "1234"))))
    (flet ((pick (index)
             (let ((agent (nth (mod index count) agents)))
               (when agent (agent-shell--select state (getf agent :id))))))
      (cond
        ((equal keysym "Escape")
         (if (and (equal (getf (agent-shell--active-agent state) :status) "working")
                  (zerop (length input)))
             (agent-shell--send state "stop")
             (setf (getf state :open) nil)))
        ((equal keysym "Return") (agent-shell--submit state))
        ((equal keysym "BackSpace") (agent-shell--backspace state))
        ((equal keysym "Delete") (agent-shell--delete state))
        ((and shift (or (equal keysym "Tab") (equal keysym "ISO_Left_Tab")))
         (pick (1- at)))
        ((equal keysym "Tab") (pick (1+ at)))
        ((and ctrl digit) (pick (- (char-code (char keysym 0)) 49)))
        ((equal keysym "Left")
         (setf (getf state :caret)
               (if ctrl (agent-shell--word-left input caret) (max 0 (1- caret)))))
        ((equal keysym "Right")
         (setf (getf state :caret)
               (if ctrl (agent-shell--word-right input caret) (min (length input) (1+ caret)))))
        ((equal keysym "Up") (agent-shell--history-move state 1))
        ((equal keysym "Down") (agent-shell--history-move state -1))
        ((equal keysym "Home") (setf (getf state :caret) 0))
        ((equal keysym "End") (setf (getf state :caret) (length input)))
        ((and ctrl (or (equal keysym "a") (equal keysym "A"))) (setf (getf state :caret) 0))
        ((and ctrl (or (equal keysym "e") (equal keysym "E"))) (setf (getf state :caret) (length input)))
        ((and ctrl (or (equal keysym "u") (equal keysym "U"))) (agent-shell--kill-to-start state))
        ((and ctrl (or (equal keysym "k") (equal keysym "K"))) (agent-shell--kill-to-end state))
        ((and ctrl (or (equal keysym "w") (equal keysym "W"))) (agent-shell--kill-word state))
        ((and ctrl (or (equal keysym "v") (equal keysym "V"))) (agent-shell--paste state))
        ((and ctrl (or (equal keysym "p") (equal keysym "P"))) (agent-shell--history-move state 1))
        ((and ctrl (or (equal keysym "n") (equal keysym "N"))) (agent-shell--history-move state -1))
        ((and ctrl (or (equal keysym "c") (equal keysym "C")))
         (when (equal (getf (agent-shell--active-agent state) :status) "working")
           (agent-shell--send state "stop")))
        ((and (not ctrl) (not alt) (plusp (length utf8))
              (not (find (char utf8 0) '(#\Tab #\Return #\Newline))))
         (agent-shell--insert state utf8))))))

(defun agent-shell--select (state id)
  (when (find id (getf state :agents) :test #'equal :key (lambda (agent) (getf agent :id)))
    (setf (getf state :active) id
          (getf state :open) t
          (getf state :scroll) 0
          (getf state :expanded) nil)
    (agent-shell--send state "select")))

(defun agent-shell--toggle (state)
  (setf (getf state :open) (not (getf state :open)))
  (when (getf state :open) (agent-shell--send state "sync")))

(defun agent-shell--ui (state command event snapshot)
  (cond
    ((equal command "agent-toggle") (agent-shell--toggle state))
    ((equal command "agent-close") (setf (getf state :open) nil))
    ((equal command "agent-clear") (agent-shell--send state "clear"))
    ((equal command "agent-stop") (agent-shell--send state "stop"))
    ((equal command "agent-send") (agent-shell--submit state))
    ((equal command "agent-mic")
     (let ((on (not (getf state :listening))))
       (setf (getf state :listening) on)
       (agent-shell--send state "voice" :listening on)))
    ((or (equal command "agent-pin") (equal command "agent-float"))
     (let ((floating (not (getf state :float))))
       (setf (getf state :float) floating)
       (unless floating
         (setf (getf state :dock-x) nil
               (getf state :dock-y) nil))))
    ((equal command "agent-drag")
     (setf (getf state :float) t
           (getf state :drag) (list :origin nil
                                    :base-x (getf state :dock-x)
                                    :base-y (getf state :dock-y)
                                    :stamp (agent-shell--now))))
    ((equal command "agent-scroll")
     (let ((delta (or (getf event :delta) 0d0)))
       (when (and (realp delta) (not (zerop delta)))
         (let* ((agent (agent-shell--active-agent state))
                (messages (getf agent :messages))
                (limit (max 0 (1- (length messages))))
                (scroll (getf state :scroll 0)))
           (setf (getf state :scroll)
                 (max 0 (min limit (+ scroll (if (> delta 0) -1 1)))))))))
    ((and (stringp command) (>= (length command) 12) (string= "agent-steps-" command :end2 12))
     (let ((index (parse-integer command :start 12 :junk-allowed t)))
       (when index
         (let ((expanded (getf state :expanded)))
           (setf (getf state :expanded)
                 (if (member index expanded)
                     (remove index expanded)
                     (cons index expanded)))))))
    ((and (stringp command) (>= (length command) 11) (string= "agent-open-" command :end2 11))
     (let ((id (subseq command 11)))
       (when (plusp (length id)) (agent-shell--select state id))))
    ((and (stringp command) (>= (length command) 13) (string= "agent-select-" command :end2 13))
     (agent-shell--select state (subseq command 13)))
    ((and (stringp command) (>= (length command) 13) (string= "agent-recall-" command :end2 13))
     (let ((id (parse-integer command :start 13 :junk-allowed t)))
       (when (and id (find id (context snapshot :windows)
                           :key (lambda (window) (getf window :id)) :test #'=))
         (setf (getf state :transient) (list (focus id :raise t))))))
    ((and (stringp command) (>= (length command) 14) (string= "agent-dismiss-" command :end2 14))
     (let ((id (parse-integer command :start 14 :junk-allowed t)))
       (when id (setf (getf state :dismissed) (adjoin id (getf state :dismissed))))))))

(defun agent-shell--dark-p (palette)
  (let ((base (theme :base palette)))
    (if (and (stringp base) (>= (length base) 7))
        (< (+ (* 299 (parse-integer base :start 1 :end 3 :radix 16))
              (* 587 (parse-integer base :start 3 :end 5 :radix 16))
              (* 114 (parse-integer base :start 5 :end 7 :radix 16)))
           127500)
        t)))

(defun agent-shell--status-color (agent look palette)
  (let ((status (getf agent :status)))
    (cond ((equal status "working") (or (getf look :working) (getf agent :color)))
          ((equal status "done") (or (getf look :done) (theme :accent palette)))
          ((equal status "error") (theme :error palette))
          ((equal status "paused") (or (getf look :supervised-color) "#ffb44c"))
          (t (theme :subtext0 palette)))))

(defun agent-shell--status-code (agent)
  (let ((status (getf agent :status)))
    (cond ((equal status "working") 1d0)
          ((equal status "done") 2d0)
          ((equal status "error") 3d0)
          ((equal status "paused") 4d0)
          (t 0d0))))

(defun agent-shell--leases (snapshot)
  (let ((value (state-value snapshot :agent-leases)))
    (cond ((and (consp value) (eq (first value) :json-array)) (second value))
          ((and (consp value) (consp (first value))) value)
          (t nil))))

(defun agent-shell--leased-p (snapshot agent)
  (let ((id (getf agent :id)))
    (or (getf agent :leased-window)
        (find id (agent-shell--leases snapshot)
              :test #'equal :key (lambda (lease) (getf lease :agent))))))

(defun agent-shell--working-p (agents)
  (find-if (lambda (agent) (equal (getf agent :status) "working")) agents))

(defun agent-shell--shader-data (state snapshot palette)
  (let* ((agents (agent-shell--stalls (getf state :agents)))
         (selected (position (getf (agent-shell--active-agent state) :id) agents
                             :test #'equal :key (lambda (agent) (getf agent :id))))
         (working (if (agent-shell--working-p agents) 1d0 0d0))
         (dark (if (agent-shell--dark-p palette) 1d0 0d0)))
    (append (list dark working (if selected (float selected 1d0) -1d0) 0.90d0)
            (loop for agent in agents
                  append (agent-shell--rgba (getf agent :color)))
            (loop for agent in agents collect (agent-shell--status-code agent))
            (loop for agent in agents
                  collect (if (agent-shell--leased-p snapshot agent) 1d0 0d0)))))

(defun agent-shell--wrap (text columns)
  (let ((value (if (stringp text) text "")))
    (if (zerop (length value))
        (list "")
        (let ((lines nil) (start 0) (length (length value)) (columns (max 8 columns)))
          (loop while (< start length)
                do (let* ((limit (min length (+ start columns)))
                          (space (position #\Space value :start start :end limit :from-end t)))
                     (when (and space (> space start)) (setf limit space))
                     (push (subseq value start limit) lines)
                     (setf start (if (< limit length)
                                     (if (char= (char value limit) #\Space) (1+ limit) limit)
                                     length))))
          (nreverse lines)))))

(defun agent-shell--text-lines (text columns font size color)
  (mapcar (lambda (line)
            (ui :text :text (if (plusp (length line)) line " ")
                      :font font :size size :line-height +agent-shell-line+ :color color))
          (agent-shell--wrap text columns)))

(defun agent-shell--seconds (steps)
  (let ((total 0))
    (dolist (step steps total)
      (let ((value (getf step :duration-ms 0)))
        (when (realp value) (incf total value))))
    (/ total 1000d0)))

(defun agent-shell--steps-summary (steps)
  (format nil "~D step~A · ~,1Fs" (length steps)
          (if (= (length steps) 1) "" "s")
          (agent-shell--seconds steps)))

(defun agent-shell--step-icon (step palette)
  (let ((status (getf step :status)))
    (cond ((equal status "running") "◌")
          ((equal status "error") "✕")
          (t "✓"))))

(defun agent-shell--steps-view (state index steps look palette)
  (let* ((font (or (getf look :font) "sans"))
         (expanded (member index (getf state :expanded)))
         (chip (agent-shell--tint (theme :surface1 palette) 204))
         (ink (theme :text palette))
         (muted (theme :subtext0 palette))
         (running (find-if (lambda (step) (equal (getf step :status) "running")) steps)))
    (ui :column :gap 4
        :children
        (cons (ui :row :padding '(3 8 3 8) :radius 8 :background chip
                  :on-click (intern (format nil "AGENT-STEPS-~D" index) :keyword)
                  :children
                  (list (ui :text :text (if expanded "▾" "▸") :font font :size 11
                            :line-height 15 :color muted)
                        (ui :text :text (format nil " ~A" (agent-shell--steps-summary steps))
                            :font font :size 11 :line-height 15 :color muted)
                        (if running
                            (ui :text :text (format nil "  ~A" (agent-shell--clip (getf running :summary) 30))
                                :font font :size 11 :line-height 15 :color (theme :accent palette))
                            (ui :text :text "" :font font :size 11 :line-height 15 :color muted))))
              (when expanded
                (loop for step in steps
                      collect (ui :row :gap 6 :align :center
                                  :children
                                  (list (ui :text :text (agent-shell--step-icon step palette)
                                            :font font :size 10 :line-height 14 :color muted)
                                        (ui :text :text (agent-shell--clip (getf step :tool) 10)
                                            :font font :size 10 :line-height 14
                                            :color (theme :accent palette))
                                        (ui :text :text (agent-shell--clip (getf step :summary) 40)
                                            :font font :size 10 :line-height 14 :color ink)
                                        (ui :text :text (format nil "~,1Fs" (/ (getf step :duration-ms 0) 1000d0))
                                            :font font :size 10 :line-height 14 :color muted)))))))))

(defun agent-shell--message-view (state index message look palette)
  (let* ((font (or (getf look :font) "sans"))
         (role (getf message :role))
         (steps (getf message :steps))
         (text (getf message :text))
         (ink (theme :text palette))
         (user (equal role "user")))
    (if user
        (ui :row :justify :end
            :children
            (list (ui :column :width 300 :padding '(6 10 6 10) :radius 14 :gap 0
                      :background (agent-shell--tint (theme :surface1 palette) 210)
                      :children (agent-shell--text-lines text 34 font 12 ink))))
        (ui :column :width 420 :gap 4 :align :start
            :children
            (append
             (when (and (consp steps) steps)
               (list (agent-shell--steps-view state index steps look palette)))
             (list (ui :column :width 420 :padding '(8 11 8 11) :radius 14 :gap 0
                       :background (agent-shell--tint (theme :mantle palette) 230)
                       :children (agent-shell--text-lines text 44 font 12 ink))))))))

(defun agent-shell--steps-height (state index steps)
  (if (and (consp steps) steps)
      (+ 25 (if (member index (getf state :expanded)) (* (length steps) 18) 0))
      0))

(defun agent-shell--message-height (state index message)
  (let* ((user (equal (getf message :role) "user"))
         (lines (max 1 (length (agent-shell--wrap (getf message :text)
                                                  (if user 34 44)))))
         (steps (getf message :steps)))
    (+ (* lines +agent-shell-line+)
       (if user 12 16)
       (if user 0 (agent-shell--steps-height state index steps)))))

(defun agent-shell--feed-tree (state look palette)
  (let* ((agent (agent-shell--active-agent state))
         (messages (getf agent :messages))
         (count (length messages))
         (scroll (min (getf state :scroll 0) (max 0 (1- count))))
         (stream (getf agent :stream))
         (working (equal (getf agent :status) "working"))
         (live-steps (and working (getf agent :steps)))
         (ink (theme :text palette))
         (muted (theme :subtext0 palette))
         (accent (getf agent :color))
         (font (or (getf look :font) "sans"))
         (tail (and working (stringp stream) (plusp (length (agent-shell--wrap stream 44)))))
         (live-height (+ (agent-shell--steps-height state -1 live-steps)
                         (if tail (+ (* (length (agent-shell--wrap stream 44)) +agent-shell-line+) 20) 0)))
         (budget (- +agent-shell-feed-limit+ 20))
         (chosen nil)
         (used live-height))
    (loop for index from (- count 1 scroll) downto 0
          while (< used budget)
          do (let* ((message (nth index messages))
                    (height (agent-shell--message-height state index message)))
               (when (or (null chosen) (<= (+ used height 6) budget))
                 (push (cons index message) chosen)
                 (incf used (+ height 6)))))
    (let* ((height (min +agent-shell-feed-limit+ (max 76 (+ used 20))))
           (children
            (append
             (loop for (index . message) in chosen
                   collect (agent-shell--message-view state index message look palette))
             (when (and (consp live-steps) live-steps)
               (list (agent-shell--steps-view state -1 live-steps look palette)))
             (when tail
               (list (ui :column :width 420 :gap 0 :padding '(8 11 8 11) :radius 14
                         :background (agent-shell--tint (theme :mantle palette) 230)
                         :children
                         (append (agent-shell--text-lines stream 44 font 12 ink)
                                 (list (ui :text :text "▏" :font font :size 12
                                           :line-height +agent-shell-line+ :color accent))))))
             (when (and (null chosen) (not tail) (null live-steps))
               (list (ui :text :text (format nil "Talk to ~A" (getf agent :name))
                         :font font :size 12 :line-height +agent-shell-line+ :color muted))))))
      (values (ui :column :width 420 :height height :padding '(10 10 10 10) :gap 6
                  :radius 18 :border 1
                  :on-click :agent-scroll
                  :border-color (agent-shell--tint (theme :surface1 palette) 204)
                  :background (agent-shell--tint (theme :base palette) 102)
                  :children children)
              height))))

(defun agent-shell--state-text (agent)
  (let ((text (getf agent :status-text)))
    (if (and (stringp text) (plusp (length text)))
        (agent-shell--clip text 24)
        (getf agent :status "idle"))))

(defun agent-shell--input-text (state)
  (let* ((input (getf state :input))
         (shown (if (> (length input) 72) (subseq input (- (length input) 72)) input))
         (caret (if (getf state :blink) "▏" "")))
    (if (plusp (length input))
        (concatenate 'string shown caret)
        "Type a prompt…")))

(defun agent-shell--dock-tree (state snapshot palette look)
  (let* ((agents (agent-shell--stalls (getf state :agents)))
         (active (agent-shell--active-agent state))
         (font (or (getf look :font) "sans"))
         (ink (theme :text palette))
         (muted (theme :subtext0 palette))
         (chip (agent-shell--tint (theme :surface1 palette) 204))
         (status-color (agent-shell--status-color active look palette))
         (lease (getf active :leased-window))
         (working (equal (getf active :status) "working"))
         (listening (getf state :listening)))
    (flet ((icon (text command &optional (size 12))
             (ui :row :padding '(3 8 3 8) :radius 8 :background chip :on-click command
                 :children (list (ui :text :text text :font font :size size
                                     :line-height 16 :color muted)))))
      (ui :stack :children
          (list
           (ui :row :width 420 :height 49 :padding '(5 0 0 0) :gap 12 :justify :center
               :children
               (loop for agent in agents
                     for index from 0
                     collect (ui :rect :width 44 :height 44 :radius 14
                                 :key (intern (format nil "AGENT-STUD-~D" index) :keyword)
                                 :on-click (intern (format nil "AGENT-SELECT-~A"
                                                           (getf agent :id))
                                                   :keyword)
                                 :background "#00000000")))
           (ui :column :width 420 :padding '(50 14 10 14) :gap 8
               :children
               (list
                (ui :row :gap 8 :align :center
                    :children
                    (remove nil
                            (list
                             (ui :text :text "⠿" :font font :size 13 :line-height 18
                                 :color muted :on-click :agent-drag)
                             (ui :text :text (getf active :name) :font font :size 13
                                 :line-height 18 :color ink)
                             (ui :rect :width 7 :height 7 :radius 4 :background status-color)
                             (ui :text :text (agent-shell--state-text active) :font font
                                 :size 11 :line-height 18 :color muted)
                             (when lease
                               (ui :row :padding '(1 7 1 7) :radius 999 :background chip
                                   :on-click (intern (format nil "AGENT-RECALL-~D"
                                                             (getf lease :id 0))
                                                     :keyword)
                                   :children
                                   (list (ui :text :text (format nil "#~D" (getf lease :id 0))
                                             :font font :size 11 :line-height 16
                                             :color (getf active :color)))))
                             (ui :rect :grow 1 :height 1 :background "#00000000")
                             (icon (if (getf state :float) "⇤" "⇥") :agent-pin)
                             (icon "⌫" :agent-clear)
                             (icon "×" :agent-close))))
                (ui :row :gap 8 :align :center
                    :children
                    (list
                     (ui :row :grow 1 :padding '(6 10 6 10) :radius 10 :background chip
                         :children
                         (list (ui :text :text (agent-shell--input-text state) :font font
                                   :size 13 :line-height 20
                                   :color (if (plusp (length (getf state :input))) ink muted))))
                     (ui :row :padding '(6 10 6 10) :radius 9 :background status-color
                         :on-click (if working :agent-stop :agent-send)
                         :children (list (ui :text :text (if working "■" "↵") :font font
                                             :size 13 :line-height 18
                                             :color +agent-shell-ink+)))
                     (ui :row :padding '(6 9 6 9) :radius 9
                         :background (if listening status-color chip)
                         :on-click :agent-mic
                         :children (list (ui :text :text "◉" :font font :size 12
                                             :line-height 18
                                             :color (if listening +agent-shell-ink+ muted)))))))))))))

(defun agent-shell--paddock-tree (state snapshot palette look)
  (let ((agents (agent-shell--stalls (getf state :agents))))
    (ui :row :width 208 :height 60 :padding '(2 12 2 12) :gap 8 :justify :center
        :children
        (loop for agent in agents
              for index from 0
              collect (ui :rect :width 40 :height 40 :radius 12
                          :key (intern (format nil "AGENT-STALL-~D" index) :keyword)
                          :on-click (intern (format nil "AGENT-OPEN-~A" (getf agent :id)) :keyword)
                          :background "#00000000")))))

(defun agent-shell--offscreen-view (state agent lease snapshot palette look side)
  (let* ((font (or (getf look :font) "sans"))
         (ink (theme :text palette))
         (muted (theme :subtext0 palette))
         (chip (agent-shell--tint (theme :surface1 palette) 204))
         (id (getf lease :id 0))
         (title (if (plusp (length (getf lease :title))) (getf lease :title)
                    (format nil "window #~D" id)))
         (status-color (agent-shell--status-color agent look palette))
         (left (eq side :left)))
    (ui :row :width 264 :height 76
        :padding (if left (list 12 12 12 74) (list 12 74 12 12))
        :gap 8 :align :center
        :children
        (list
         (ui :column :grow 1 :gap 2
             :children
             (list (ui :row :gap 6 :align :center
                       :children
                       (list (ui :rect :width 7 :height 7 :radius 4 :background status-color)
                             (ui :text :text (getf agent :name) :font font :size 11
                                 :line-height 15 :color (getf agent :color))
                             (ui :text :text (agent-shell--state-text agent) :font font
                                 :size 10 :line-height 15 :color muted)))
                   (ui :text :text (agent-shell--clip title 30) :font font :size 12
                       :line-height 16 :color ink)))
         (ui :column :gap 4
             :children
             (list (ui :row :padding '(3 8 3 8) :radius 8
                       :background (getf agent :color)
                       :on-click (intern (format nil "AGENT-RECALL-~D" id) :keyword)
                       :children (list (ui :text :text "Recall" :font font :size 10
                                           :line-height 14 :color +agent-shell-ink+)))
                   (ui :row :padding '(3 8 3 8) :radius 8 :background chip
                       :on-click (intern (format nil "AGENT-DISMISS-~D" id) :keyword)
                       :children (list (ui :text :text "×" :font font :size 10
                                           :line-height 14 :color muted)))))))))

(defun agent-shell--drag (state event)
  (let* ((drag (getf state :drag))
         (origin (getf drag :origin))
         (x (getf event :x 0))
         (y (getf event :y 0)))
    (cond
      ((null origin)
       (setf (getf state :drag) (list :origin (list x y)
                                      :base-x (getf drag :base-x)
                                      :base-y (getf drag :base-y)
                                      :stamp (agent-shell--now))))
      (t
       (setf (getf state :dock-x) (+ (or (getf drag :base-x) 0) (- x (first origin)))
             (getf state :dock-y) (+ (or (getf drag :base-y) 0) (- y (second origin))))
       (setf (getf (getf state :drag) :stamp) (agent-shell--now))))))

(defun agent-shell--output (snapshot)
  (first (context snapshot :outputs)))

(defun agent-shell--seam-x (snapshot output)
  (let* ((ox (getf output :x 0))
         (oy (getf output :y 0))
         (ow (getf output :width 0))
         (oh (getf output :height 0))
         (boxes (loop for box in (context snapshot :window-geometry)
                      when (and (>= (+ (getf box :x 0) (getf box :width 0)) (+ ox 40))
                                (<= (getf box :x 0) (- (+ ox ow) 40))
                                (>= (+ (getf box :y 0) (getf box :height 0)) (+ oy 40))
                                (<= (getf box :y 0) (- (+ oy oh) 40)))
                      collect box))
         (sorted (sort boxes (lambda (a b) (< (getf a :x 0) (getf b :x 0)))))
         (center (+ ox (/ ow 2)))
         (best nil))
    (loop for rest on sorted
          while (cdr rest)
          do (let* ((a (first rest))
                    (b (first (cdr rest)))
                    (right (+ (getf a :x 0) (getf a :width 0)))
                    (left (getf b :x 0))
                    (gap (- left right))
                    (top (max (getf a :y 0) (getf b :y 0)))
                    (bottom (min (+ (getf a :y 0) (getf a :height 0))
                                 (+ (getf b :y 0) (getf b :height 0)))))
               (when (and (>= gap -8) (<= gap 40) (> bottom top))
                 (let ((x (/ (+ right left) 2)))
                   (when (or (null best)
                             (< (abs (- x center)) (abs (- best center))))
                     (setf best x))))))
    best))

(defun agent-shell--clamp (value low high)
  (if (< high low) low (max low (min high value))))

(defun agent-shell--dock-place (state output)
  (let* ((ow (getf output :width 0))
         (oh (getf output :height 0))
         (dx (or (getf state :dock-x) (max 0 (round (- ow 420) 2))))
         (dy (or (getf state :dock-y) (max 0 (- oh 172))))
         (dx (agent-shell--clamp dx 0 (max 0 (- ow 420))))
         (dy (agent-shell--clamp dy 0 (max 0 (- oh 160)))))
    (setf (getf state :dock-x) dx
          (getf state :dock-y) dy)
    (list dx dy)))

(defun agent-shell--paddock-place (state snapshot output)
  (let* ((ow (getf output :width 0))
         (oh (getf output :height 0))
         (seam (agent-shell--seam-x snapshot output))
         (ox (getf output :x 0))
         (y (agent-shell--clamp (- oh 76) 0 (max 0 (- oh 60)))))
    (if seam
        (list (agent-shell--clamp (round (- (- seam ox) 104)) 0 (max 0 (- ow 208))) y)
        (list (agent-shell--clamp (- ow 224) 0 (max 0 (- ow 208))) y))))

(defparameter +agent-shell-dock-glsl+
  "int llama_body_row(int r) {
    if (r == 1) return 1920;
    if (r == 2) return 3712;
    if (r == 3) return 1920;
    if (r == 4 || r == 5) return 384;
    if (r == 6) return 385;
    if (r == 7 || r == 8) return 511;
    if (r == 9) return 510;
    if (r == 10) return 330;
    return 0;
}
int llama_tip_row(int r) {
    if (r == 0) return 640;
    if (r == 11) return 330;
    return 0;
}
float shell_box(vec2 p, vec2 half_size, float r) {
    vec2 q = abs(p) - half_size + vec2(r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}
float shell_smin(float a, float b, float k) {
    float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    return mix(b, a, h) - k * h * (1.0 - h);
}
bool shell_llama(vec2 s, vec2 c) {
    vec2 lp = floor(vec2(s.x - c.x + 12.0, c.y + 12.0 - s.y) / 2.0);
    if (lp.x < 0.0 || lp.x > 11.0 || lp.y < 0.0 || lp.y > 11.0) return false;
    int bit = 1 << (11 - int(lp.x));
    int row = int(lp.y);
    return (llama_body_row(row) & bit) != 0 || (llama_tip_row(row) & bit) != 0;
}
vec4 shell_word(int i) {
    return i == 0 ? iData[0] : i == 1 ? iData[1] : i == 2 ? iData[2] : i == 3 ? iData[3]
        : i == 4 ? iData[4] : i == 5 ? iData[5] : iData[6];
}
float shell_data(int k) {
    vec4 w = shell_word(k / 4);
    int c = k - (k / 4) * 4;
    return c == 0 ? w.x : c == 1 ? w.y : c == 2 ? w.z : w.w;
}
vec3 shell_coat(int i) {
    return vec3(shell_data(4 + i * 4), shell_data(5 + i * 4), shell_data(6 + i * 4));
}
float shell_status(int i) { return shell_data(20 + i); }
float shell_leased(int i) { return shell_data(24 + i); }
vec2 shell_stud(int i) {
    return vec2(126.0 + float(i) * 56.0, 133.0);
}
void mainImage(out vec4 color, in vec2 p) {
    float scale = max(iResolution.x / 420.0, 1.0);
    vec2 s = p / scale;
    float dark = iData[0].x;
    float selected = iData[0].z;
    float opacity = iData[0].w;
    int sel = int(floor(selected + 0.5));
    float d_card = shell_box(s - vec2(210.0, 60.0), vec2(209.0, 59.0), 18.0);
    float d_fused = d_card;
    if (selected > -0.5) {
        float d_sel = shell_box(s - shell_stud(sel), vec2(22.0, 22.0), 14.0);
        d_fused = shell_smin(d_card, d_sel, 10.0);
    }
    float d_union = d_fused;
    for (int i = 0; i < 4; i++) {
        if (i != sel) d_union = min(d_union, shell_box(s - shell_stud(i), vec2(22.0, 22.0), 14.0));
    }
    if (d_union > 1.0) {
        color = vec4(0.0);
        return;
    }
    float solid = 1.0 - smoothstep(-0.9, 0.9, d_union);
    vec3 glass = mix(beneath(p).rgb, frost(p).rgb, 0.86);
    vec3 plate = mix(vec3(0.965, 0.972, 0.985), vec3(0.100, 0.112, 0.140), dark);
    vec3 col = mix(glass, plate, mix(0.55, 0.62, dark));
    col *= 1.0 - 0.10 * clamp((s.y - 1.0) / 118.0, 0.0, 1.0) * dark;
    for (int i = 0; i < 4; i++) {
        float d = shell_box(s - shell_stud(i), vec2(22.0, 22.0), 14.0);
        if (i != sel) d = max(d, 119.0 - s.y);
        float inside = 1.0 - smoothstep(-0.9, 0.9, d);
        vec3 coat = shell_coat(i);
        if (shell_status(i) < 0.5) coat = mix(coat, plate, 0.22);
        col = mix(col, coat, inside);
        solid = max(solid, inside);
    }
    for (int i = 0; i < 4; i++) {
        float lift = shell_status(i) == 1.0 ? abs(sin(iTime * 3.2 + float(i) * 0.9)) * 2.0 : 0.0;
        if (shell_llama(s, shell_stud(i) - vec2(0.0, lift))) col = vec3(0.09, 0.08, 0.06);
    }
    for (int i = 0; i < 4; i++) {
        vec2 c = shell_stud(i);
        if (shell_status(i) == 2.0) {
            float dot = 1.0 - smoothstep(2.4, 3.6, length(s - c - vec2(14.0, -14.0)));
            col = mix(col, shell_coat(i), dot);
            solid = max(solid, dot);
        }
        if (shell_leased(i) > 0.5) {
            float ring = 1.0 - smoothstep(0.0, 1.4, abs(shell_box(s - c, vec2(25.0, 25.0), 16.0)));
            if (i != sel) ring *= step(119.0, s.y);
            col = mix(col, mix(vec3(0.03), vec3(1.0), dark), ring * 0.85);
            solid = max(solid, ring * 0.90);
        }
    }
    float rim = 1.0 - smoothstep(0.0, 1.5, abs(d_fused + 0.7));
    col = mix(col, mix(vec3(0.0), vec3(1.0), dark), rim * (0.16 + 0.22 * dark));
    color = vec4(col * solid * opacity, solid * opacity);
}
")

(defparameter +agent-shell-paddock-glsl+
  "int llama_body_row(int r) {
    if (r == 1) return 1920;
    if (r == 2) return 3712;
    if (r == 3) return 1920;
    if (r == 4 || r == 5) return 384;
    if (r == 6) return 385;
    if (r == 7 || r == 8) return 511;
    if (r == 9) return 510;
    if (r == 10) return 330;
    return 0;
}
int llama_tip_row(int r) {
    if (r == 0) return 640;
    if (r == 11) return 330;
    return 0;
}
float shell_box(vec2 p, vec2 half_size, float r) {
    vec2 q = abs(p) - half_size + vec2(r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}
float shell_smin(float a, float b, float k) {
    float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    return mix(b, a, h) - k * h * (1.0 - h);
}
bool shell_llama(vec2 s, vec2 c) {
    vec2 lp = floor(vec2(s.x - c.x + 12.0, c.y + 12.0 - s.y) / 2.0);
    if (lp.x < 0.0 || lp.x > 11.0 || lp.y < 0.0 || lp.y > 11.0) return false;
    int bit = 1 << (11 - int(lp.x));
    int row = int(lp.y);
    return (llama_body_row(row) & bit) != 0 || (llama_tip_row(row) & bit) != 0;
}
vec4 shell_word(int i) {
    return i == 0 ? iData[0] : i == 1 ? iData[1] : i == 2 ? iData[2] : i == 3 ? iData[3]
        : i == 4 ? iData[4] : i == 5 ? iData[5] : iData[6];
}
float shell_data(int k) {
    vec4 w = shell_word(k / 4);
    int c = k - (k / 4) * 4;
    return c == 0 ? w.x : c == 1 ? w.y : c == 2 ? w.z : w.w;
}
vec3 shell_coat(int i) {
    return vec3(shell_data(4 + i * 4), shell_data(5 + i * 4), shell_data(6 + i * 4));
}
float shell_status(int i) { return shell_data(20 + i); }
float shell_leased(int i) { return shell_data(24 + i); }
vec2 shell_stud(int i) {
    return vec2(32.0 + float(i) * 48.0, 30.0);
}
void mainImage(out vec4 color, in vec2 p) {
    float scale = max(iResolution.x / 208.0, 1.0);
    vec2 s = p / scale;
    float dark = iData[0].x;
    float opacity = iData[0].w;
    float d_pill = shell_box(s - vec2(104.0, 30.0), vec2(103.0, 29.0), 20.0);
    if (d_pill > 1.0) {
        color = vec4(0.0);
        return;
    }
    float solid = 1.0 - smoothstep(-0.9, 0.9, d_pill);
    vec3 glass = mix(beneath(p).rgb, frost(p).rgb, 0.86);
    vec3 plate = mix(vec3(0.965, 0.972, 0.985), vec3(0.100, 0.112, 0.140), dark);
    vec3 col = mix(glass, plate, mix(0.55, 0.62, dark));
    for (int i = 0; i < 4; i++) {
        float d = shell_box(s - shell_stud(i), vec2(20.0, 20.0), 12.0);
        float inside = 1.0 - smoothstep(-0.9, 0.9, d);
        vec3 coat = shell_coat(i);
        if (shell_status(i) < 0.5) coat = mix(coat, plate, 0.22);
        col = mix(col, coat, inside);
        solid = max(solid, inside);
    }
    for (int i = 0; i < 4; i++) {
        float lift = shell_status(i) == 1.0 ? abs(sin(iTime * 3.2 + float(i) * 0.9)) * 2.0 : 0.0;
        if (shell_llama(s, shell_stud(i) - vec2(0.0, lift))) col = vec3(0.09, 0.08, 0.06);
    }
    for (int i = 0; i < 4; i++) {
        vec2 c = shell_stud(i);
        if (shell_status(i) == 2.0) {
            float dot = 1.0 - smoothstep(2.4, 3.6, length(s - c - vec2(14.0, -14.0)));
            col = mix(col, shell_coat(i), dot);
            solid = max(solid, dot);
        }
        if (shell_leased(i) > 0.5) {
            float ring = 1.0 - smoothstep(0.0, 1.4, abs(shell_box(s - c, vec2(22.5, 22.5), 14.0)));
            col = mix(col, mix(vec3(0.03), vec3(1.0), dark), ring * 0.85);
            solid = max(solid, ring * 0.90);
        }
    }
    float rim = 1.0 - smoothstep(0.0, 1.5, abs(d_pill + 0.7));
    col = mix(col, mix(vec3(0.0), vec3(1.0), dark), rim * (0.16 + 0.22 * dark));
    color = vec4(col * solid * opacity, solid * opacity);
}
")

(defparameter +agent-shell-teardrop-glsl+
  "int llama_body_row(int r) {
    if (r == 1) return 1920;
    if (r == 2) return 3712;
    if (r == 3) return 1920;
    if (r == 4 || r == 5) return 384;
    if (r == 6) return 385;
    if (r == 7 || r == 8) return 511;
    if (r == 9) return 510;
    if (r == 10) return 330;
    return 0;
}
int llama_tip_row(int r) {
    if (r == 0) return 640;
    if (r == 11) return 330;
    return 0;
}
float shell_box(vec2 p, vec2 half_size, float r) {
    vec2 q = abs(p) - half_size + vec2(r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}
float shell_smin(float a, float b, float k) {
    float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    return mix(b, a, h) - k * h * (1.0 - h);
}
bool shell_llama(vec2 s, vec2 c) {
    vec2 lp = floor(vec2(s.x - c.x + 12.0, c.y + 12.0 - s.y) / 2.0);
    if (lp.x < 0.0 || lp.x > 11.0 || lp.y < 0.0 || lp.y > 11.0) return false;
    int bit = 1 << (11 - int(lp.x));
    int row = int(lp.y);
    return (llama_body_row(row) & bit) != 0 || (llama_tip_row(row) & bit) != 0;
}
void mainImage(out vec4 color, in vec2 p) {
    float scale = max(iResolution.x / 264.0, 1.0);
    vec2 s = p / scale;
    float dark = iData[1].y;
    float mirror = iData[1].x;
    vec3 coat = iData[0].rgb;
    float opacity = iData[0].a;
    float d_card = shell_box(s - vec2(132.0, 38.0), vec2(131.0, 37.0), 16.0);
    vec2 badge = vec2(mirror > 0.5 ? 226.0 : 38.0, 38.0);
    float d_badge = length(s - badge) - 26.0;
    if (d_card > 1.0) {
        color = vec4(0.0);
        return;
    }
    float solid = 1.0 - smoothstep(-0.9, 0.9, d_card);
    vec3 glass = mix(beneath(p).rgb, frost(p).rgb, 0.86);
    vec3 plate = mix(vec3(0.965, 0.972, 0.985), vec3(0.100, 0.112, 0.140), dark);
    vec3 col = mix(glass, plate, mix(0.55, 0.62, dark));
    float inside = 1.0 - smoothstep(-0.9, 0.9, d_badge);
    col = mix(col, coat, inside);
    if (shell_llama(s, badge)) col = vec3(0.09, 0.08, 0.06);
    float rim = 1.0 - smoothstep(0.0, 1.5, abs(d_card + 0.7));
    col = mix(col, mix(vec3(0.0), vec3(1.0), dark), rim * 0.30);
    color = vec4(col * solid * opacity, solid * opacity);
}
")

(defun agent-shell--cmd-json (state)
  (let* ((cmd (or (getf state :cmd) (list :seq 0 :cmd "sync")))
         (name (or (getf cmd :cmd) "sync"))
         (pairs (list (cons "seq" (or (getf cmd :seq) 0))
                      (cons "cmd" name))))
    (when (member name '("prompt" "stop" "clear" "select") :test #'equal)
      (push (cons "agent" (or (getf cmd :agent) (getf state :active))) pairs))
    (when (equal name "prompt")
      (push (cons "prompt" (or (getf cmd :prompt) "")) pairs))
    (when (equal name "voice")
      (push (cons "listening" (json-boolean (getf cmd :listening))) pairs))
    (when (equal name "model")
      (push (cons "model" (or (getf cmd :model) (getf state :model))) pairs))
    (apply #'json-object (nreverse pairs))))

(defun agent-shell--offscreen-side (snapshot window-id)
  (let* ((output (first (context snapshot :outputs)))
         (center (/ (or (getf output :width 0) 0) 2))
         (box (find window-id (context snapshot :window-geometry)
                    :key (lambda (item) (getf item :id)))))
    (if (and box (< (+ (getf box :x 0) (/ (getf box :width 0) 2)) center))
        :left :right)))

(defun agent-shell--offscreen (state snapshot)
  (let ((seen 0) (items nil))
    (dolist (agent (getf state :agents) (nreverse items))
      (let ((lease (getf agent :leased-window)))
        (when (and lease
                   (not (member (getf lease :id) (getf state :dismissed)))
                   (or (getf lease :offscreen)
                       (not (find (getf lease :id) (context snapshot :window-geometry)
                                  :key (lambda (box) (getf box :id))))))
          (push (list :agent agent :lease lease
                      :side (agent-shell--offscreen-side snapshot (getf lease :id))
                      :index seen)
                items)
          (incf seen))))))

(defun agent-shell--state-json (state snapshot)
  (let ((offscreen (agent-shell--offscreen state snapshot)))
    (json-object (cons "open" (json-boolean (getf state :open)))
                 (cons "active" (getf state :active))
                 (cons "listening" (json-boolean (getf state :listening)))
                 (cons "model" (getf state :model))
                 (cons "input" (getf state :input))
                 (cons "paddock" (json-boolean (not (getf state :open))))
                 (cons "dock" (json-boolean (getf state :open)))
                 (cons "agents"
                       (apply #'json-array
                              (loop for agent in (getf state :agents)
                                    for id = (getf agent :id)
                                    collect (json-object
                                             (cons "id" id)
                                             (cons "status" (getf agent :status))
                                             (cons "messages" (length (getf agent :messages)))
                                             (cons "steps" (length (getf agent :steps)))
                                             (cons "leased" (json-boolean
                                                             (and (agent-shell--leased-p snapshot agent) t)))))))
                 (cons "offscreen"
                       (apply #'json-array
                              (loop for item in offscreen
                                    collect (json-object
                                             (cons "agent" (getf (getf item :agent) :id))
                                             (cons "window" (getf (getf item :lease) :id 0))
                                             (cons "title" (getf (getf item :lease) :title))
                                             (cons "side" (if (eq (getf item :side) :left)
                                                              "left" "right")))))))))

(defun agent-shell--effects (state snapshot)
  (let* ((palette (or (state-value snapshot :theme) +agent-shell-theme+))
         (look (state-value snapshot :agent-look))
         (output (agent-shell--output snapshot))
         (working (agent-shell--working-p (getf state :agents)))
         (data (agent-shell--shader-data state snapshot palette))
         (clock (list :clock (or (getf state :epoch) 0d0)
                      :until (if working 2000000000d0 0d0)))
         (effects (list (define-command "agent-toggle"
                          :description "Toggle the agent shell dock")
                        (define-command "agent-shell-key"
                          :description "Type into the agent shell composer")
                        (bind-key '(:super) "a" "agent-toggle")
                        (serve-method "agent_sync" :agent-sync)
                        (serve-state "agent_shell" (agent-shell--state-json state snapshot))
                        (announce "agent_cmd" (agent-shell--cmd-json state)))))
    (when output
      (let ((out-name (getf output :name))
            (out-height (getf output :height 0)))
        (if (getf state :open)
            (let* ((place (agent-shell--dock-place state output))
                   (dx (first place))
                   (dy (second place)))
              (multiple-value-bind (feed feed-height) (agent-shell--feed-tree state look palette)
                (push (shell-surface :agent-feed feed
                                     :output out-name :width 420 :height feed-height
                                     :anchors '(:top :left)
                                     :margin (list (max 8 (- dy feed-height 8)) 0 0 dx)
                                     :layer :overlay :placement :view
                                     :blur 18 :background "#00000000")
                      effects))
              (push (shell-surface :agent-dock
                                   (agent-shell--dock-tree state snapshot palette look)
                                   :output out-name :width 420 :height 160
                                   :anchors '(:top :left) :margin (list dy 0 0 dx)
                                   :layer :overlay :placement :view
                                   :background (append (list :glsl +agent-shell-dock-glsl+
                                                             :data data)
                                                       clock))
                    effects))
            (let* ((place (agent-shell--paddock-place state snapshot output))
                   (px (first place))
                   (py (second place)))
              (push (shell-surface :agent-paddock
                                   (agent-shell--paddock-tree state snapshot palette look)
                                   :output out-name :width 208 :height 60
                                   :anchors '(:top :left) :margin (list py 0 0 px)
                                   :layer :overlay :placement :view
                                   :background (append (list :glsl +agent-shell-paddock-glsl+
                                                             :data data)
                                                       clock))
                    effects)))
        (let ((items (agent-shell--offscreen state snapshot))
              (dark (if (agent-shell--dark-p palette) 1d0 0d0)))
          (loop for item in items
                for slot from 0
                do (let* ((agent (getf item :agent))
                          (lease (getf item :lease))
                          (side (getf item :side))
                          (left (eq side :left))
                          (color (getf agent :color))
                          (y (agent-shell--clamp (+ (max 0 (round (- out-height 76) 2))
                                                    (* slot 84))
                                                 0 (max 0 (- out-height 76)))))
                     (push (shell-surface
                            (intern (format nil "AGENT-OFFSCREEN-~A" (getf agent :id)) :keyword)
                            (agent-shell--offscreen-view state agent lease snapshot palette
                                                         look side)
                            :output out-name :width 264 :height 76
                            :anchors (if left '(:top :left) '(:top :right))
                            :margin (if left (list y 0 0 16) (list y 16 0 0))
                            :layer :overlay :placement :view
                            :background (list :glsl +agent-shell-teardrop-glsl+
                                              :data (append (agent-shell--rgba color 0.95d0)
                                                            (list (if left 0d0 1d0)
                                                                  dark 0d0 0d0))))
                            effects))))))
    (when (getf state :open)
      (push (keyboard-grab :otherwise "agent-shell-key") effects)
      (push (interval :agent-blink 600) effects))
    (dolist (exec (getf state :execs))
      (push (exec-async (getf exec :name) "wl-paste --no-newline") effects))
    (when (getf state :drag)
      (push (grab nil :pointer) effects)
      (push (interval :agent-drag-hold 40) effects))
    (if (getf state :transient)
        (append (getf state :transient) effects)
        effects)))

(defun agent-shell-update (snapshot state event)
  (let* ((state (agent-shell--state state))
         (etype (getf event :type))
         (mine (equal (getf event :owner) "agent-shell"))
         (commands nil))
    (unless (getf state :epoch)
      (setf (getf state :epoch) (agent-shell--now)))
    (cond
      ((and (eq etype :ipc) (equal (getf event :method) "agent_sync"))
       (agent-shell--sync state (getf event :params))
       (push (ipc-reply (json-object (cons "ok" t))) commands))
      ((and (eq etype :ipc) (equal (getf event :method) "agent_shell"))
       (push (ipc-reply (agent-shell--state-json state snapshot)) commands))
      ((and (eq etype :ui) mine)
       (agent-shell--ui state (getf event :command) event snapshot))
      ((and (eq etype :key) mine (equal (getf event :command) "agent-shell-key"))
       (agent-shell--key state event))
      ((and (eq etype :command) mine (equal (getf event :name) "agent-toggle"))
       (agent-shell--toggle state))
      ((eq etype :exec)
       (agent-shell--exec-event state event))
      ((and (eq etype :timer) (eq (getf event :name) :agent-blink))
       (when (getf state :open)
         (setf (getf state :blink) (not (getf state :blink)))))
      ((and (eq etype :timer) (eq (getf event :name) :agent-drag-hold))
       (when (and (getf state :drag)
                  (> (- (agent-shell--now)
                        (or (getf (getf state :drag) :stamp) 0d0))
                     0.30d0))
         (setf (getf state :drag) nil)))
      ((and (eq etype :grab) (getf state :drag))
       (agent-shell--drag state event)))
    (let ((effects (agent-shell--effects state snapshot)))
      (setf (getf state :transient) nil)
      (values state effects commands))))

