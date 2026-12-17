(defparameter +json-wire-version+ 3)

(defun json-object-p (value)
  (and (consp value) (eq (first value) :json-object)))

(defun json-boolean (value) (if value t +json-false+))

(defun ipc-rectangle (record)
  (json-object (cons "x" (getf record :x)) (cons "y" (getf record :y))
               (cons "w" (getf record :width)) (cons "h" (getf record :height))))

(defun ipc-window-record (window context focus)
  (let* ((id (getf window :id))
         (box (find id (getf context :window-geometry) :key (lambda (entry) (getf entry :id))))
         (client (find id (runtime-client-geometries)
                       :key (lambda (entry) (getf entry :id)))))
    (list :id id :identifier (getf window :identifier) :box box
          :json (json-object
                 (cons "id" id) (cons "identifier" (getf window :identifier))
                 (cons "app_id" (or (getf window :app-id) ""))
                 (cons "title" (or (getf window :title) ""))
                 (cons "geometry" (and box (ipc-rectangle box)))
                 (cons "mapped" (json-boolean box))
                 (cons "focused" (json-boolean (eql id focus)))
                 (cons "fullscreen" (json-boolean (getf window :fullscreen)))
                 (cons "maximized" (json-boolean (getf window :maximize)))
                 (cons "logical_width" (if client (getf client :width 0) 0))
                 (cons "logical_height" (if client (getf client :height 0) 0))))))

(defun ipc-window-records (context)
  (let ((focus (focused-window)))
    (loop for window in (sort (copy-list (runtime-windows)) #'<
                              :key (lambda (window) (getf window :id)))
          collect (ipc-window-record window context focus))))

(defun ipc-windows (context)
  (apply #'json-array (mapcar (lambda (record) (getf record :json))
                              (ipc-window-records context))))

(defun ipc-outputs (context)
  (apply #'json-array
         (loop for output in (getf context :outputs)
               for area = (or (find (getf output :name) (getf context :workareas)
                                    :test #'equal :key (lambda (entry) (getf entry :name)))
                              output)
               collect (json-object (cons "name" (getf output :name))
                                    (cons "geometry" (ipc-rectangle output))
                                    (cons "usable" (ipc-rectangle area))
                                    (cons "scale" (/ (getf output :scale-120 120) 120d0))
                                    (cons "transform" (getf output :transform 0))))))

(defun ipc-view (context)
  (let ((view (getf context :view)))
    (json-object (cons "x" (getf view :x 0)) (cons "y" (getf view :y 0))
                 (cons "zoom" (getf view :zoom 1d0)))))

(defun ipc-cursor-geometry (params)
  "The source rectangle a recorder asked about, in global physical pixels.
PARAMS carries either \"output\" (an output name) or \"window\" (a window
identifier)."
  (let ((output-name (and params (json-get params "output")))
        (identifier (and params (json-get params "window"))))
    (cond
      ((stringp output-name)
       (let ((output (find output-name (runtime-outputs)
                           :test #'equal :key (lambda (entry) (getf entry :name)))))
         (and output
              (list :x (getf output :x) :y (getf output :y)
                    :width (getf output :width) :height (getf output :height)
                    :transform (getf output :transform 0)))))
      ((stringp identifier)
       (let ((window (find identifier (runtime-windows)
                           :test #'equal :key (lambda (entry) (getf entry :identifier)))))
         (and window
              (find (getf window :id) (getf (runtime-effective) :window-geometry)
                    :key (lambda (box) (getf box :id)))))))))

(defun %cursor-image-chunks (image)
  (apply #'json-array
         (loop for start from 0 below (length image) by 60000
               collect (subseq image start (min (length image) (+ start 60000))))))

(defun ipc-cursor (params)
  "Cursor position and image for ScreenCast METADATA mode. Coordinates are
relative to the requested output or window so the portal need not know the
compositor's layout. The image is sent only when GENERATION changes."
  (let* ((have (or (and params (json-get params "generation")) 0))
         (state (or (%cursor-state have) (error "Cannot serialize cursor state.")))
         (geometry (ipc-cursor-geometry params))
         (hidden (getf state :hidden))
         (x (getf state :x 0))
         (y (getf state :y 0))
         (local-x (if geometry (round (- x (getf geometry :x))) (round x)))
         (local-y (if geometry (round (- y (getf geometry :y))) (round y)))
         (visible (and geometry (not hidden)
                       (zerop (getf geometry :transform 0))
                       (<= (getf geometry :x) x) (< x (+ (getf geometry :x) (getf geometry :width)))
                       (<= (getf geometry :y) y) (< y (+ (getf geometry :y) (getf geometry :height))))))
    (apply #'json-object
           (append
            (list (cons "visible" (json-boolean visible))
                  (cons "hidden" (json-boolean hidden))
                  (cons "generation" (getf state :generation 0))
                  (cons "x" local-x) (cons "y" local-y)
                  (cons "hotspot_x" (getf state :hotspot-x 0))
                  (cons "hotspot_y" (getf state :hotspot-y 0))
                  (cons "width" (getf state :width 0))
                  (cons "height" (getf state :height 0))
                  (cons "stride" (getf state :stride 0))
                  (cons "scale" (/ (getf state :scale-120 120) 120d0)))
            (when (getf state :image)
              (list (cons "image" (%cursor-image-chunks (getf state :image)))
                    (cons "format" (getf state :format 0))))))))

(defun resolved-ipc-effects (mounts kind)
  "Records retain their winning source identity as well as their copied value."
  (let ((records nil))
    (dolist (mounted mounts records)
      (dolist (effect (mounted-effects mounted))
        (when (eq (effect-kind effect) kind)
          (let* ((args (effect-arguments effect)) (name (first args))
                 (record (list name (mounted-spec mounted) (rest args)))
                 (old (assoc name records :test #'equal)))
            (if old (setf (cdr old) (cdr record))
                (setf records (nconc records (list record))))))))))

(defun ipc-method-record (method)
  (find method (resolved-ipc-effects (runtime-mounts) :method)
        :test #'equal :key #'first))

(defun ipc-invoke-method (method params)
  "Run the extension method METHOD for PARAMS, or its state value. Signals for a
method no mount owns."
  (let ((record (ipc-method-record method)))
    (unless record (error "unknown_method: unknown method: ~A" method))
    (destructuring-bind (name spec mode-value) record
      (declare (ignore name))
      (ecase (first mode-value)
        (:state (second mode-value))
        (:command
         (when (runtime-ipc-call) (error "Nested IPC dispatch is not supported."))
         (when (>= (runtime-ipc-sequence) most-positive-fixnum)
           (error "IPC request identity space exhausted."))
         (let* ((token (1+ (runtime-ipc-sequence)))
                (call (list :token token :result nil :replied nil)))
           (%r! :ipc-sequence token)
           (unwind-protect
                (progn
                  (%r! :ipc-call call)
                  (let ((failure nil))
                    (%catch (lambda ()
                              (dispatch-event (list :type :ipc :owner (spec-name spec)
                                                    :method method
                                                    :command (second mode-value) :params params
                                                    :call token)))
                            (lambda (text) (setf failure text)))
                    (when failure
                      (record-error failure)
                      (error "~A" failure)))
                  (getf call :result))
             (%r! :ipc-call nil))))))))

(defun ipc-command-argument (value)
  "A JSON argument value as the Lisp value the command takes."
  (cond ((eq value +json-false+) nil)
        ((and (consp value) (eq (first value) :json-array)) (second value))
        (t value)))

(defun ipc-command-arguments (json)
  "A JSON object of command arguments as a plist of keyword/value pairs."
  (if (null json)
      nil
      (progn
        (unless (json-object-p json) (error "command arguments must be an object."))
        (loop for (key . value) in (second json)
              collect (intern (string-upcase key) :keyword)
              collect (ipc-command-argument value)))))

(defun ipc-command-value (value)
  "A resolved command argument as JSON data."
  (cond ((keywordp value) (string-downcase value))
        ((consp value) (apply #'json-array
                              (loop for item in value
                                    collect (if (stringp item) item (princ-to-string item)))))
        (t value)))

(defun ipc-command-report (report)
  (when report
    (apply #'json-object
           (loop for (key value) on report by #'cddr
                 collect (cons (string-downcase key) (ipc-command-value value))))))

(defun ipc-command-result (result)
  "The JSON form of a ran command: its name and the values it ran with, plus the
report a session command returned."
  (apply #'json-object
         (append (list (cons "name" (getf result :name))
                       (cons "arguments"
                             (apply #'json-object
                                    (loop for (key value) on (getf result :arguments) by #'cddr
                                          collect (cons (string-downcase key)
                                                        (ipc-command-value value))))))
                 (when (getf result :result)
                   (list (cons "result" (ipc-command-report (getf result :result))))))))

(defun ipc-command-argument-json (spec)
  (apply #'json-object
         (append (list (cons "name" (string-downcase (getf spec :name)))
                       (cons "type" (string-downcase (getf spec :type)))
                       (cons "required" (json-boolean (and (getf spec :required) t)))
                       (cons "description" (getf spec :description)))
                 (when (getf spec :values)
                   (list (cons "values"
                               (apply #'json-array
                                      (loop for value in (getf spec :values)
                                            collect (string-downcase value))))))
                 (when (getf spec :maximum)
                   (list (cons "maximum" (getf spec :maximum))))
                 (when (getf spec :default-p)
                   (list (cons "default" (ipc-command-value (getf spec :default))))))))

(defun ipc-binding-modifiers (mask)
  (let ((mods nil))
    (when (logtest 64 mask) (push "Super" mods))
    (when (logtest 8 mask) (push "Alt" mods))
    (when (logtest 4 mask) (push "Ctrl" mods))
    (when (logtest 1 mask) (push "Shift" mods))
    (nreverse mods)))

(defun ipc-binding-chord (binding)
  (let* ((mods (ipc-binding-modifiers (getf binding :modifiers 0)))
         (parts (append mods (list (or (getf binding :keysym) ""))))
         (result ""))
    (dolist (part parts result)
      (setf result (if (zerop (length result)) part
                       (concatenate 'string result "+" part))))))

(defun ipc-binding-arguments-json (args)
  (apply #'json-object
         (loop for (key value) on args by #'cddr
               collect (cons (string-downcase key) (ipc-command-value value)))))

(defun ipc-bindings (context)
  (apply #'json-array
         (loop for binding in (sort (copy-list (getf context :bindings)) #'<
                                    :key (lambda (b) (getf b :order 0)))
               for call = (getf binding :call)
               for is-callback = (and (consp call) (eq (first call) :callback))
               for cmd = (if is-callback nil (first call))
               for args = (if is-callback nil (rest call))
               collect (apply #'json-object
                              (append
                               (list (cons "chord" (ipc-binding-chord binding))
                                     (cons "modifiers"
                                           (apply #'json-array
                                                  (ipc-binding-modifiers (getf binding :modifiers 0))))
                                     (cons "keysym" (or (getf binding :keysym) ""))
                                     (cons "owner" (or (getf binding :owner) ""))
                                     (cons "description" (or (getf binding :description) "")))
                               (when cmd
                                 (list (cons "command" cmd)
                                       (cons "arguments" (ipc-binding-arguments-json args)))))))))

(defun ipc-command-keys (context name)
  (loop for binding in (sort (copy-list (getf context :bindings)) #'<
                             :key (lambda (b) (getf b :order 0)))
        for call = (getf binding :call)
        when (and (consp call) (stringp (first call)) (equal (first call) name))
          collect (ipc-binding-chord binding)))

(defun ipc-commands (context)
  (apply #'json-array
         (loop for entry in (getf context :commands)
               collect (json-object
                        (cons "name" (getf entry :name))
                        (cons "owner" (getf entry :owner))
                        (cons "description" (getf entry :description))
                        (cons "keys" (apply #'json-array
                                            (ipc-command-keys context (getf entry :name))))
                        (cons "arguments"
                              (apply #'json-array
                                     (loop for spec in (getf entry :arguments)
                                           collect (ipc-command-argument-json spec))))))))

(defun ipc-lease-entry (lease)
  (json-object (cons "active" (json-boolean (getf lease :active)))
               (cons "window" (getf lease :window 0))
               (cons "supervised" (json-boolean (getf lease :supervised)))
               (cons "paused" (json-boolean (getf lease :paused)))
               (cons "mode" (or (getf lease :mode) "none"))
               (cons "agent" (or (getf lease :agent) ""))
               (cons "color" (or (getf lease :color) ""))
               (cons "tip" (or (getf lease :tip) ""))
               (cons "session" (or (getf lease :session) ""))))

(defun ipc-lease-json (status)
  (json-object (cons "active" (json-boolean (getf status :active)))
               (cons "window" (getf status :window 0))
               (cons "supervised" (json-boolean (getf status :supervised)))
               (cons "paused" (json-boolean (getf status :paused)))
               (cons "mode" (or (getf status :mode) "none"))
               (cons "agent" (or (getf status :agent) ""))
               (cons "color" (or (getf status :color) ""))
               (cons "tip" (or (getf status :tip) ""))
               (cons "session" (or (getf status :session) ""))
               (cons "leases" (apply #'json-array
                                     (mapcar #'ipc-lease-entry
                                             (getf status :leases))))))

(defun ipc-text-param (params key)
  (let ((value (and (json-object-p params) (json-get params key))))
    (if (stringp value) value "")))

(defun ipc-bound-session ()
  (let ((session (and (fboundp '%ipc-session) (%ipc-session))))
    (and (stringp session) (plusp (length session)) session)))

(defun ipc-owner-param (params)
  (let* ((bound (ipc-bound-session))
         (session (and (json-object-p params)
                       (let ((value (json-get params "session")))
                         (and (stringp value) value))))
         (owner (and (json-object-p params)
                     (let ((value (json-get params "owner")))
                       (and (stringp value) value)))))
    (if bound
        (progn
          (when (and session (not (equal session bound)))
            (error "session does not match the bound session."))
          (when (and owner (not (equal owner bound)))
            (error "owner does not match the bound session."))
          bound)
        (cond
          ((stringp session) session)
          ((stringp owner) owner)
          (t "")))))

(defun ipc-lease (params)
  (unless (json-object-p params) (error "lease needs an object with window."))
  (let* ((window (json-get params "window"))
         (supervised (let ((v (json-get params "supervised")))
                       (and v (not (eq v +json-false+)))))
         (status nil)
         (payload nil))
    (unless (integerp window) (error "lease requires an integer window id."))
    (setf status (%agent-lease window supervised
                               (ipc-text-param params "agent")
                               (ipc-text-param params "color")
                               (ipc-text-param params "tip")
                               (ipc-owner-param params)))
    (setf payload (ipc-lease-json status))
    payload))

(defun ipc-owner-supplied (params)
  (and (json-object-p params)
       (let ((value (json-get params "session")))
         (cond ((stringp value) value)
               (t (let ((owner (json-get params "owner")))
                    (and (stringp owner) owner)))))))

(defun ipc-unlease (params)
  (let* ((all (and (json-object-p params)
                   (let ((value (json-get params "all")))
                     (and value (not (eq value +json-false+))))))
         (bound (ipc-bound-session))
         (agent (ipc-text-param params "agent"))
         (window (let ((value (and (json-object-p params) (json-get params "window"))))
                   (cond ((integerp value) value)
                         ((and value (not (eq value +json-false+)))
                          (error "unlease window must be an integer."))
                         (t 0))))
         (session (ipc-owner-param params)))
    (cond
      (all
       (when bound
         (error "unlease all is only allowed on an unbound connection."))
       (ipc-lease-json (%agent-unlease "" 0 "" t)))
      ((and (not bound) (ipc-owner-supplied params)
            (plusp (length (ipc-owner-supplied params))))
       (error "unlease by session requires a bound connection."))
      (t (ipc-lease-json (%agent-unlease agent window session nil))))))

(defun ipc-lease-status (params)
  (ipc-lease-json (%agent-status (ipc-text-param params "agent")
                                 (ipc-owner-param params))))

(defun ipc-number-param (params key &optional (default 0d0))
  (let ((value (json-get params key)))
    (if (numberp value) (float value 1d0) default)))

(defun ipc-window-logical-size (window)
  "The committed logical size of WINDOW, which normalized coordinates span."
  (let ((record (find window (runtime-client-geometries)
                      :key (lambda (entry) (getf entry :id)))))
    (unless (and record (plusp (getf record :width)) (plusp (getf record :height)))
      (error "window_gone: window ~D has no logical size." window))
    (values (getf record :width) (getf record :height))))

(defun ipc-norm-coordinate (value size)
  "VALUE in 0..1000 of SIZE, as a logical coordinate."
  (unless (and (integerp value) (<= 0 value 1000))
    (error "normalized coordinate ~S is outside 0..1000." value))
  (round (* value size) 1000))

(defun ipc-act (params)
  (unless (json-object-p params) (error "act needs an object with window and action."))
  (let* ((window (json-get params "window"))
         (action (json-get params "action"))
         (norm (let ((value (json-get params "norm")))
                 (and value (not (eq value +json-false+)))))
         (x (ipc-number-param params "x" 0d0))
         (y (ipc-number-param params "y" 0d0))
         (dx (ipc-number-param params "dx" 0d0))
         (dy (ipc-number-param params "dy" 0d0))
         (button (or (and (stringp (json-get params "button")) (json-get params "button")) "left"))
         (count (let ((c (json-get params "count"))) (if (integerp c) c 1)))
         (text (or (and (stringp (json-get params "text")) (json-get params "text")) ""))
         (key (or (and (stringp (json-get params "key")) (json-get params "key")) ""))
         (agent (ipc-text-param params "agent"))
         (session (ipc-owner-param params)))
    (unless (integerp window) (error "act requires an integer window id."))
    (unless (stringp action) (error "act requires an action string."))
    (when (and norm (member action '("click" "double_click" "move" "scroll" "drag")
                           :test #'equal))
      (multiple-value-bind (lw lh) (ipc-window-logical-size window)
        (cond
          ((member action '("click" "double_click" "move" "scroll") :test #'equal)
           (setf x (ipc-norm-coordinate (json-get params "x") lw)
                 y (ipc-norm-coordinate (json-get params "y") lh)))
          ((equal action "drag")
           (setf x (ipc-norm-coordinate (json-get params "x") lw)
                 y (ipc-norm-coordinate (json-get params "y") lh)
                 dx (ipc-norm-coordinate (json-get params "dx") lw)
                 dy (ipc-norm-coordinate (json-get params "dy") lh))))))
    (let ((res (%agent-act window action x y dx dy button count text key agent session)))
      (json-object (cons "ok" (json-boolean (getf res :ok)))
                   (cons "window" (getf res :window 0))
                   (cons "action" (or (getf res :action) action))
                   (cons "mode" (or (getf res :mode) ""))))))

(defun ipc-agent-session ()
  (or (ipc-bound-session) (error "agent_session required.")))

(defun ipc-agent-result (res session action)
  (json-object (cons "ok" (json-boolean (getf res :ok)))
               (cons "window" (getf res :window 0))
               (cons "action" (or (getf res :action) action))
               (cons "seat" "seat-ai")
               (cons "session" session)))

(defun ipc-agent-window (params what)
  (let ((window (and (json-object-p params) (json-get params "window"))))
    (unless (integerp window) (error "~A requires an integer window id." what))
    window))

(defun ipc-agent-position (params window)
  (let* ((norm (let ((value (and (json-object-p params) (json-get params "norm"))))
                 (and value (not (eq value +json-false+)))))
         (x (ipc-number-param params "x" 0d0))
         (y (ipc-number-param params "y" 0d0)))
    (when norm
      (multiple-value-bind (lw lh) (ipc-window-logical-size window)
        (setf x (ipc-norm-coordinate (json-get params "x") lw)
              y (ipc-norm-coordinate (json-get params "y") lh))))
    (values x y)))

(defun ipc-agent-focus (params)
  (let* ((session (ipc-agent-session))
         (window (ipc-agent-window params "agent_focus")))
    (multiple-value-bind (x y) (ipc-agent-position params window)
      (ipc-agent-result (%agent-ai-focus window x y session) session "focus"))))

(defun ipc-agent-key (params)
  (unless (json-object-p params) (error "agent_key needs an object with window and key."))
  (let* ((session (ipc-agent-session))
         (window (ipc-agent-window params "agent_key"))
         (key (json-get params "key")))
    (unless (stringp key) (error "agent_key requires a key string."))
    (ipc-agent-result (%agent-ai-key window key session) session "key")))

(defun ipc-agent-text (params)
  (unless (json-object-p params) (error "agent_text needs an object with window and text."))
  (let* ((session (ipc-agent-session))
         (window (ipc-agent-window params "agent_text"))
         (text (json-get params "text")))
    (unless (stringp text) (error "agent_text requires a text string."))
    (ipc-agent-result (%agent-ai-text window text session) session "text")))

(defun ipc-agent-click (params)
  (unless (json-object-p params) (error "agent_click needs an object with window."))
  (let* ((session (ipc-agent-session))
         (window (ipc-agent-window params "agent_click"))
         (button (or (and (stringp (json-get params "button")) (json-get params "button")) "left"))
         (count (let ((value (json-get params "count"))) (if (integerp value) value 1))))
    (multiple-value-bind (x y) (ipc-agent-position params window)
      (ipc-agent-result (%agent-ai-click window x y button count session) session "click"))))

(defun ipc-agent-clear (params)
  (let ((session (ipc-agent-session)))
    (%agent-ai-clear session)
    (json-object (cons "ok" (json-boolean t)) (cons "seat" "seat-ai")
                 (cons "session" session))))

(defun ipc-agent-status (params)
  (let ((status (%agent-ai-status)))
    (json-object (cons "window" (getf status :window 0))
                 (cons "session" (or (getf status :session) ""))
                 (cons "keyboard" (json-boolean (getf status :keyboard)))
                 (cons "pointer" (json-boolean (getf status :pointer)))
                 (cons "seat" "seat-ai"))))

(defun ipc-capture-crop (params)
  "The crop rectangle in normalized window space, or NIL when none was asked."
  (let ((value (and (json-object-p params) (json-get params "crop"))))
    (when value
      (unless (and (consp value) (eq (first value) :json-array)
                   (= (length (second value)) 4)
                   (every #'integerp (second value)))
        (error "capture crop must be [x y w h] integers."))
      (destructuring-bind (x y w h) (second value)
        (unless (and (<= 0 x) (<= 0 y) (<= 0 w) (<= 0 h)
                     (plusp w) (plusp h) (<= (+ x w) 1000) (<= (+ y h) 1000))
          (error "capture crop ~S is outside the window." (second value)))
        (list x y w h)))))

(defun ipc-capture (params)
  (let* ((window (and (json-object-p params) (json-get params "window")))
         (path (or (and (json-object-p params) (stringp (json-get params "path"))
                        (json-get params "path"))
                   ""))
         (max-dim (and (json-object-p params)
                       (let ((value (json-get params "max_dim")))
                         (if (and (integerp value) (not (minusp value))) value 1280))))
         (crop (ipc-capture-crop params))
         (target (if (integerp window) window (focused-window))))
    (unless (and (integerp target) (plusp target))
      (error "capture requires a window id (or a focused window)."))
    (let ((res (if crop
                   (%capture-window target path (or max-dim 1280)
                                    (first crop) (second crop)
                                    (third crop) (fourth crop))
                   (%capture-window target path (or max-dim 1280)))))
      (apply #'json-object
             (append
              (list (cons "path" (or (getf res :path) ""))
                    (cons "window" (getf res :window 0))
                    (cons "width" (getf res :width 0))
                    (cons "height" (getf res :height 0))
                    (cons "logical_width" (getf res :logical-width 0))
                    (cons "logical_height" (getf res :logical-height 0)))
              (when crop
                (list (cons "crop" (apply #'json-array crop)))))))))

(defun ipc-command (params)
  (unless (json-object-p params)
    (error "command needs {~S: NAME, ~S: {...}}." "name" "arguments"))
  (let ((name (json-get params "name")))
    (unless (stringp name) (error "command needs a name string."))
    (ipc-command-result
     (run-command name (ipc-command-arguments (json-get params "arguments"))))))

(defun publish-json-context (context mounts)
  "Emit the events between the last published context and CONTEXT, at commit.
Nothing is built while no client subscribes; the first subscriber's baseline
starts from the present state instead."
  (unless (%json-subscribed-p)
    (when (%r :ipc-baseline-sent) (%r! :ipc-baseline-sent nil))
    (return-from publish-json-context))
  (let* ((windows (sort (copy-list (runtime-windows)) #'< :key (lambda (window) (getf window :id))))
         (ids (mapcar (lambda (window) (getf window :id)) windows))
         (outputs (ipc-outputs context))
         (focus (focused-window))
         (old (runtime-ipc-published-context))
         (announcements (resolved-ipc-effects mounts :announce)))
    (dolist (window windows)
      (unless (member (getf window :id) (getf old :windows))
        (%json-broadcast "window_open" (getf (ipc-window-record window context focus) :json))))
    (dolist (id (getf old :windows))
      (unless (member id ids)
        (%json-broadcast "window_close" (json-object (cons "id" id)))))
    (unless (eql focus (getf old :focus))
      (%json-broadcast "focus_change" (json-object (cons "id" focus))))
    (unless (equal outputs (getf old :outputs))
      (%json-broadcast "outputs_changed" outputs))
    (dolist (record announcements)
      (let ((previous (assoc (first record) (runtime-ipc-published-announcements) :test #'equal)))
        (unless (and previous (eq (second record) (second previous))
                     (equal (third record) (third previous)))
          (%json-broadcast (first record) (first (third record))))))
    (dolist (previous (runtime-ipc-published-announcements))
      (unless (assoc (first previous) announcements :test #'equal)
        (%json-broadcast (first previous) nil)))
    (%r! :ipc-published-context (list :windows ids :outputs outputs :focus focus))
    (%r! :ipc-published-announcements announcements)))

(defun ipc-publish-baseline (context mounts)
  "Replay the present state as events, so a first subscriber starts from it."
  (let ((windows (ipc-window-records context))
        (outputs (ipc-outputs context))
        (focus (focused-window))
        (announcements (resolved-ipc-effects mounts :announce)))
    (dolist (record windows) (%json-broadcast "window_open" (getf record :json)))
    (%json-broadcast "focus_change" (json-object (cons "id" focus)))
    (%json-broadcast "outputs_changed" outputs)
    (dolist (record announcements)
      (%json-broadcast (first record) (first (third record))))
    (%r! :ipc-published-context
         (list :windows (mapcar (lambda (record) (getf record :id)) windows)
               :outputs outputs :focus focus))
    (%r! :ipc-published-announcements announcements)))

(defparameter *input-events* '("pointer_motion" "pointer_button" "key")
  "Event names that need the core's input stream, which is off until asked for.")

(defun ipc-subscribe (params)
  "Validate a subscription and replay the present state to the first subscriber.
The reply's \"events\" lets the core record the filter."
  (let* ((events (and (json-object-p params) (json-get params "events" :absent)))
         (all (or (null params) (eq events :absent))))
    (unless (or all (and (consp events) (eq (first events) :json-array)
                         (every #'stringp (second events))))
      (error "invalid subscribe params (expected {~S: [~S]})" "events" "..."))
    (let* ((names (unless all (second events)))
           (wants-input (or all (some (lambda (name)
                                        (member name *input-events* :test #'equal))
                                      names)))
           (session (and (fboundp '%ipc-read-only-p) (%ipc-read-only-p))))
      (when (and session names wants-input)
        (error "the session socket does not carry input events."))
      (when (and wants-input (not session))
        (%input-stream 1))
      (unless (%r :ipc-baseline-sent)
        (%r! :ipc-baseline-sent t)
        (ipc-publish-baseline (runtime-effective) (runtime-mounts)))
      (json-object (cons "events" (if names (apply #'json-array names) "all"))))))

(defun ipc-screencast-select (params)
  "Answer a ScreenCast selection request: the fallback when no mount reads
:screencast, otherwise a pending token the selected mount answers later."
  (if (notany (lambda (mounted) (member :screencast (mount-context-reads mounted)))
              (runtime-mounts))
      (json-object (cons "action" "fallback"))
      (let* ((token (1+ (runtime-ipc-sequence)))
             (types (and params (json-get params "types"))))
        (%r! :ipc-sequence token)
        (dispatch-event (list :type :screencast :token token
                              :app-id (or (and params (json-get params "app_id")) "")
                              :monitor (and (member "monitor" (second types) :test #'equal) t)
                              :window (and (member "window" (second types) :test #'equal) t)))
        (json-object (cons "action" "pending") (cons "token" token)))))

(defun ipc-request (method params)
  "The reply payload for one JSON method: the built-in methods and the methods
mounted extensions own."
  (cond
    ((equal method "version")
     (json-object (cons "wire" +json-wire-version+)
                  (cons "version" (or (%getenv "TOMOE_VERSION") "dev"))))
    ((equal method "windows") (ipc-windows (runtime-effective)))
    ((equal method "outputs") (ipc-outputs (runtime-effective)))
    ((equal method "cursor") (ipc-cursor params))
    ((equal method "view") (ipc-view (runtime-effective)))
    ((equal method "commands") (ipc-commands (runtime-effective)))
    ((equal method "bindings") (ipc-bindings (runtime-effective)))
    ((equal method "command") (ipc-command params))
    ((equal method "lease") (ipc-lease params))
    ((equal method "unlease") (ipc-unlease params))
    ((equal method "lease_status") (ipc-lease-status params))
    ((equal method "act") (ipc-act params))
    ((member method '("agent_focus" "agent-focus") :test #'equal) (ipc-agent-focus params))
    ((member method '("agent_key" "agent-key") :test #'equal) (ipc-agent-key params))
    ((member method '("agent_text" "agent-text") :test #'equal) (ipc-agent-text params))
    ((member method '("agent_click" "agent-click") :test #'equal) (ipc-agent-click params))
    ((member method '("agent_clear" "agent-clear") :test #'equal) (ipc-agent-clear params))
    ((member method '("agent_status" "agent-status") :test #'equal) (ipc-agent-status params))
    ((equal method "capture") (ipc-capture params))
    ((equal method "subscribe") (ipc-subscribe params))
    ((equal method "quit") (%quit) t)
    ((equal method "screencast_select") (ipc-screencast-select params))
    (t (ipc-invoke-method method params))))
