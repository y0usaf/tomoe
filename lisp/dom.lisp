;;;; The DOM vocabulary: semantic UI nodes for the CSS design system.
;;;
;;; A node is the plist
;;;
;;;   (:el TAG [:key KEY] [:id ID] [:class CLASSES] [:data ATTRIBUTES] [:style DECLARATIONS]
;;;            [:text TEXT] [:on-click COMMAND] [:on-hover COMMAND] [:children NODES])
;;;
;;; in exactly that order, with absent properties left out:
;;;
;;;   TAG         a string from +DOM-TAGS+, matched by CSS type selectors
;;;   KEY         a string; siblings with the same key keep their identity (hover,
;;;               focus, transitions) across re-emission, otherwise TAG and index do
;;;   ID          a string, matched by #id
;;;   CLASSES     a string of distinct class names separated by single spaces
;;;   ATTRIBUTES  an alist ((:NAME . "value") ...), each the attribute data-NAME
;;;   DECLARATIONS a string of inline declarations, the highest author rule
;;;   TEXT        the node's own text
;;;   COMMAND     a keyword, delivered to the owner as a :ui event like :on-click
;;;               on the older nodes
;;;   NODES       a list of :el nodes and older (:kind ...) nodes, which nest both ways
;;;
;;; EL builds one from friendlier arguments and CANONICAL-EL checks one; both
;;; return the form above, so a tree built either way compares with EQUAL. The
;;; kit's look is share/ui/kit.css over share/ui/theme-*.css; STYLESHEET adds an
;;; extension's own sheet.

(in-package #:tomoe)

(defparameter +dom-tags+
  '("div" "span" "row" "col" "label" "button" "img" "icon" "svg-shape"
    "bar" "pill" "badge" "meter" "card" "toast" "dialog" "menu" "item" "tooltip"
    "kbd" "rule" "spinner" "progress" "avatar" "stack")
  "The tags an :el node may have: the element defaults of share/ui/ua.css and
the components of share/ui/kit.css.")

(defparameter +dom-keys+
  '(:key :id :class :data :style :text :on-click :on-hover :children)
  "An :el node's properties, in the order its canonical plist keeps them.")

(defparameter +dom-states+ '(:tone :size :active :urgent :leaving)
  "Shorthands EL accepts for the kit's state attributes: (:tone :ok) is
data-tone=\"ok\", (:active t) is data-active=\"true\", NIL leaves it out.")

(defparameter +dom-limits+
  '(:nodes 1024 :depth 32 :children 512 :classes 32 :data 32 :text 65536
    :style 4096 :value 1024 :name 128 :sheet 65536 :path 4096)
  "Bounds on one :el tree and one stylesheet.")

(defun %dom-limit (key) (getf +dom-limits+ key))

(defun %dom-string (value limit what &optional (empty t))
  "VALUE, a string of at most LIMIT characters without NUL."
  (unless (and (stringp value) (<= (length value) limit)
               (or empty (plusp (length value))) (not (position %nul value)))
    (error "~A must be a~A string of at most ~D characters without NUL."
           what (if empty "" " nonempty") limit))
  value)

(defun %dom-word (value what)
  "VALUE, a string or keyword, as the lowercase name CSS matches: letters,
digits, - and _, not starting with a digit."
  (let ((name (cond ((keywordp value) (%lower value))
                    ((stringp value) value)
                    (t (error "~A must be a string or a keyword, got ~S." what value)))))
    (unless (and (<= 1 (length name) (%dom-limit :name))
                 (not (digit-char-p (char name 0)))
                 (dotimes (i (length name) t)
                   (let ((c (char name i)))
                     (unless (or (alphanumericp c) (char= c #\-) (char= c #\_)) (return nil)))))
      (error "~A ~S is not a CSS name (letters, digits, - and _)." what value))
    name))

(defun %dom-tag (tag)
  (let ((name (if (keywordp tag) (%lower tag) tag)))
    (unless (and (stringp name) (member name +dom-tags+ :test #'string=))
      (error "Unsupported :el tag ~S; expected one of ~{~A~^ ~}." tag +dom-tags+))
    name))

(defun %dom-number (value)
  "VALUE as the text CSS reads: an integer as is, a real to three places."
  (if (integerp value)
      (format nil "~D" value)
      (let* ((text (format nil "~,3F" (%double-float value)))
             (end (length text)))
        (loop while (char= (char text (1- end)) #\0) do (decf end))
        (when (char= (char text (1- end)) #\.) (decf end))
        (subseq text 0 end))))

(defun %dom-key (value)
  (cond ((keywordp value) (%dom-string (%lower value) (%dom-limit :name) ":el :key" nil))
        ((stringp value) (%dom-string value (%dom-limit :name) ":el :key" nil))
        ((and (integerp value) (<= 0 value)) (format nil "~D" value))
        (t (error ":el :key must be a string, a keyword or a nonnegative integer, got ~S." value))))

(defun %dom-split-words (text)
  (let ((words nil) (start nil))
    (dotimes (i (length text))
      (if (member (char text i) '(#\Space #\Tab #\Newline))
          (when start (push (subseq text start i) words) (setf start nil))
          (unless start (setf start i))))
    (when start (push (subseq text start) words))
    (nreverse words)))

(defun %dom-class (value)
  "VALUE, a string of names or a list of strings and keywords, as one string of
distinct names, or NIL when it names none."
  (let ((words (cond ((stringp value) (%dom-split-words (%dom-string value 4096 ":el :class")))
                     ((listp value) (%ui-list value (%dom-limit :classes) ":el :class") value)
                     (t (error ":el :class must be a string or a list, got ~S." value))))
        (names nil))
    (dolist (word words)
      (let ((name (%dom-word word ":el class")))
        (unless (member name names :test #'string=) (push name names))))
    (when (> (length names) (%dom-limit :classes))
      (error ":el :class names more than ~D classes." (%dom-limit :classes)))
    (when names (format nil "~{~A~^ ~}" (nreverse names)))))

(defun %dom-value (value)
  "An attribute VALUE as its string: T is \"true\", a keyword its name."
  (cond ((eq value t) "true")
        ((stringp value) (%dom-string value (%dom-limit :value) ":el data value"))
        ((keywordp value) (%lower value))
        ((realp value) (%dom-number value))
        (t (error ":el data values are strings, keywords, numbers or T, got ~S." value))))

(defun %dom-data (value)
  "VALUE, an alist ((:NAME . VALUE) ...) or a plist (:NAME VALUE ...), as the
canonical alist; an entry whose value is NIL is left out."
  (%ui-list value (* 2 (%dom-limit :data)) ":el :data")
  (let ((pairs (if (and value (keywordp (first value)))
                   (progn
                     (unless (evenp (length value)) (error ":el :data plist needs name/value pairs."))
                     (loop for (name item) on value by #'cddr collect (cons name item)))
                   value))
        (result nil))
    (dolist (pair pairs)
      (unless (and (consp pair) (keywordp (car pair)))
        (error ":el :data entries are (:NAME . VALUE) with a keyword name, got ~S." pair))
      (let ((name (intern (string-upcase (%dom-word (car pair) ":el data name")) :keyword)))
        (when (assoc name result) (error "Duplicate :el data attribute ~S." name))
        (push (cons name (and (cdr pair) (%dom-value (cdr pair)))) result)))
    (when (> (length result) (%dom-limit :data))
      (error ":el :data has more than ~D attributes." (%dom-limit :data)))
    (remove-if-not #'cdr (nreverse result))))

(defun %dom-style (value)
  (%dom-string value (%dom-limit :style) ":el :style")
  (when (or (position #\{ value) (position #\} value))
    (error ":el :style is a list of declarations, without braces: ~S." value))
  value)

(defun %dom-walk (node depth budget)
  "NODE checked and rebuilt in canonical order; BUDGET is a cons counting nodes."
  (when (or (> (incf (car budget)) (%dom-limit :nodes)) (> depth (%dom-limit :depth)))
    (error ":el tree exceeds ~D nodes or depth ~D." (%dom-limit :nodes) (%dom-limit :depth)))
  (unless (and (consp node) (eq (first node) :el))
    (if (and (consp node) (eq (first node) :kind))
        (return-from %dom-walk (canonical-ui node))
        (error "Not a UI node: ~S" node)))
  (%ui-properties node (cons :el +dom-keys+))
  (let ((result (list :el (%dom-tag (second node)))))
    (dolist (key +dom-keys+)
      (let* ((value (getf node key))
             (canonical
               (when value
                 (ecase key
                   (:key (%dom-key value))
                   (:id (%dom-word value ":el :id"))
                   (:class (%dom-class value))
                   (:data (%dom-data value))
                   (:style (%dom-style value))
                   (:text (%dom-string value (%dom-limit :text) ":el :text"))
                   ((:on-click :on-hover) (%ui-key value))
                   (:children
                    (%ui-list value (%dom-limit :children) ":el :children")
                    (mapcar (lambda (child) (%dom-walk child (1+ depth) budget)) value))))))
        (when canonical (setf result (append result (list key canonical))))))
    result))

(defun canonical-el (node)
  "NODE, an (:el TAG ...) plist, checked against the vocabulary and its bounds
and rebuilt in canonical order."
  (%dom-walk node 1 (list 0)))

(defun %dom-node-p (value)
  (and (consp value) (member (first value) '(:el :kind))))

(defun el (tag &rest arguments)
  "An :el node. ARGUMENTS mixes properties (:key :id :class :data :style :text
:on-click :on-hover :children, and the state shorthands :tone :size :active
:urgent :leaving) with children: nodes, lists of nodes, strings and NILs, which
are skipped. A lone string is the node's :text; strings among other children
become spans."
  (let ((properties nil) (data nil) (children nil))
    (loop while arguments
          do (let ((item (pop arguments)))
               (cond ((keywordp item)
                      (unless arguments (error "EL property ~S has no value." item))
                      (let ((value (pop arguments)))
                        (cond ((member item +dom-states+) (push (cons item value) data))
                              ((not (member item +dom-keys+))
                               (error "Unsupported :el property ~S." item))
                              ((member item properties) (error "Duplicate :el property ~S." item))
                              ((eq item :children) (setf children (append (reverse value) children)))
                              (t (setf properties (list* item value properties))))))
                     ((null item) nil)
                     ((or (stringp item) (%dom-node-p item)) (push item children))
                     ((consp item) (dolist (child item) (when child (push child children))))
                     (t (error "EL child must be a node, a string or a list of nodes, got ~S." item)))))
    (setf children (remove nil (nreverse children)))
    (when (and (= (length children) 1) (stringp (first children)) (not (getf properties :text)))
      (setf properties (list* :text (first children) properties)
            children nil))
    (when data
      (setf properties (list* :data (append (let ((given (getf properties :data)))
                                              (if (and given (keywordp (first given)))
                                                  (loop for (n v) on given by #'cddr collect (cons n v))
                                                  given))
                                            (nreverse data))
                              (%plist-remove :data properties))))
    (when children
      (setf properties
            (list* :children (mapcar (lambda (child)
                                       (if (stringp child) (list :el "span" :text child) child))
                                     children)
                   properties)))
    (canonical-el (list* :el tag properties))))

;;; The kit: one constructor per component of share/ui/kit.css. Each takes its
;;; content first and then anything EL takes, plus the parts it names.

(defun %kit-split (arguments keys)
  "ARGUMENTS split into the plist of KEYS it names and everything else, in order."
  (let ((taken nil) (rest nil))
    (loop while arguments
          do (let ((item (pop arguments)))
               (if (and (keywordp item) arguments)
                   (let ((value (pop arguments)))
                     (if (member item keys)
                         (setf taken (list* item value taken))
                         (setf rest (list* value item rest))))
                   (push item rest))))
    (values taken (nreverse rest))))

(defun %kit-text (value)
  (cond ((null value) nil)
        ((stringp value) value)
        ((realp value) (%dom-number value))
        ((keywordp value) (%lower value))
        (t (error "Kit text must be a string, a number or a keyword, got ~S." value))))

(defun %kit-fraction (value maximum)
  (unless (and (realp value) (realp maximum) (plusp maximum))
    (error "A meter needs a real value and a positive :max, got ~S and ~S." value maximum))
  (max 0 (min 1 (/ value maximum))))

(defun %kit-width (fraction)
  (let ((permille (round (* 1000 fraction))))
    (format nil "width: ~D.~D%" (floor permille 10) (mod permille 10))))

(defun kit-bar (&rest arguments) (apply #'el "bar" arguments))
(defun kit-menu (&rest arguments) (apply #'el "menu" arguments))
(defun kit-stack (&rest arguments) (apply #'el "stack" arguments))
(defun kit-rule (&rest arguments) (apply #'el "rule" arguments))

(defun kit-pill (text &rest arguments)
  "A rounded chip; :active fills it with its tone or the accent."
  (apply #'el "pill" (append arguments (list (%kit-text text)))))

(defun kit-badge (count &rest arguments)
  "A solid count."
  (apply #'el "badge" (append arguments (list (%kit-text count)))))

(defun kit-kbd (key &rest arguments) (apply #'el "kbd" (append arguments (list (%kit-text key)))))
(defun kit-tooltip (text &rest arguments) (apply #'el "tooltip" (append arguments (list (%kit-text text)))))
(defun kit-icon (glyph &rest arguments) (apply #'el "icon" (append arguments (list (%kit-text glyph)))))

(defun kit-button (label &rest arguments)
  "A button; give it :on-click, and :class \"primary\" or \"quiet\" for those looks."
  (apply #'el "button" (append arguments (list (%kit-text label)))))

(defun kit-meter (value &rest arguments)
  "A level bar: VALUE out of :MAX (1 by default), its fill's width animating
between values."
  (multiple-value-bind (own rest) (%kit-split arguments '(:max))
    (apply #'el "meter"
           (append rest (list (el "div" :class "fill"
                                  :style (%kit-width (%kit-fraction value (getf own :max 1)))))))))

(defun kit-progress (value &rest arguments)
  "A full-width track: VALUE out of :MAX, or sweeping when VALUE is NIL."
  (multiple-value-bind (own rest) (%kit-split arguments '(:max))
    (apply #'el "progress"
           (append (unless value (list :data '((:indeterminate . t))))
                   rest
                   (list (if value
                             (el "div" :class "fill"
                                 :style (%kit-width (%kit-fraction value (getf own :max 1))))
                             (el "div" :class "fill")))))))

(defun kit-gauge (label value &rest arguments)
  "A reading: LABEL in capitals, :READING (VALUE as a percent by default) and a
meter of VALUE out of :MAX."
  (multiple-value-bind (own rest) (%kit-split arguments '(:max :reading :tone :size :class))
    (let ((maximum (getf own :max 100)))
      (apply #'el "col"
             :class (list* "gauge" (and (getf own :class) (list (getf own :class))))
             (append rest
                     (list (el "row"
                               (el "label" :class "caps muted" (%kit-text label))
                               (el "label" :class "value"
                                   (or (%kit-text (getf own :reading))
                                       (format nil "~D%" (round (* 100 (%kit-fraction value maximum)))))))
                           (kit-meter value :max maximum :tone (getf own :tone)
                                      :size (getf own :size))))))))

(defun kit-spinner (&rest arguments)
  "Three beads breathing in turn."
  (apply #'el "spinner" (append arguments (list (el "div") (el "div") (el "div")))))

(defun kit-avatar (initials &rest arguments)
  "INITIALS in a disc, or the picture at :SRC."
  (multiple-value-bind (own rest) (%kit-split arguments '(:src))
    (apply #'el "avatar"
           (append rest (list (if (getf own :src)
                                  (el "img" :data (list (cons :src (getf own :src))))
                                  (%kit-text initials)))))))

(defun kit-card (&rest arguments)
  "A raised panel: :TITLE, :META and :BODY parts, then any children."
  (multiple-value-bind (own rest) (%kit-split arguments '(:title :meta :body))
    (apply #'el "card"
           (list* (when (getf own :meta) (el "row" :class "meta caps" (getf own :meta)))
                  (when (getf own :title) (el "label" :class "title" (getf own :title)))
                  (when (getf own :body) (el "label" :class "body" (getf own :body)))
                  rest))))

(defun kit-toast (title &rest arguments)
  "A notification card: its mark, :APP and :TIME above TITLE, :BODY under it,
then :ACTIONS, a list of nodes. :URGENT rings it red; :LEAVING plays its exit
before the producer drops it."
  (multiple-value-bind (own rest) (%kit-split arguments '(:app :time :body :actions))
    (let ((app (getf own :app)) (time (getf own :time)))
      (apply #'el "toast"
             (append (list (el "div" :class "mark")
                           (el "col"
                               (when (or app time)
                                 (el "row" :class "meta caps"
                                     (when app (el "label" :class "app clip" app))
                                     (when time (el "label" :class "time" time))))
                               (el "label" :class "title" (%kit-text title))
                               (when (getf own :body) (el "label" :class "body" (getf own :body)))
                               (when (getf own :actions)
                                 (el "row" :class "actions" (getf own :actions)))))
                     rest)))))

(defun kit-dialog (title &rest arguments)
  "A modal panel: TITLE, :BODY, then :ACTIONS, a list of buttons."
  (multiple-value-bind (own rest) (%kit-split arguments '(:body :actions))
    (apply #'el "dialog"
           (list* (el "label" :class "title" (%kit-text title))
                  (when (getf own :body) (el "label" :class "body" (getf own :body)))
                  (when (getf own :actions) (el "row" :class "actions" (getf own :actions)))
                  rest))))

(defun kit-item (label &rest arguments)
  "A menu row: an :ICON glyph, LABEL, then a :HINT or a :KBD at the far end."
  (multiple-value-bind (own rest) (%kit-split arguments '(:icon :hint :kbd))
    (apply #'el "item"
           (list* (when (getf own :icon) (el "icon" (getf own :icon)))
                  (el "span" :class "label" (%kit-text label))
                  (when (getf own :hint) (el "span" :class "hint" (getf own :hint)))
                  (when (getf own :kbd) (kit-kbd (getf own :kbd)))
                  rest))))

;;; Stylesheets

(defun canonical-stylesheet (arguments)
  "(NAME :LAYER LAYER :CSS TEXT) or (NAME :LAYER LAYER :PATH FILE), checked."
  (unless (consp arguments) (error "A stylesheet needs a name."))
  (let ((name (first arguments)) (options (rest arguments)))
    (%ui-key name)
    (%ui-properties options '(:layer :css :path))
    (let ((layer (getf options :layer))
          (css (getf options :css))
          (path (getf options :path)))
      (when (eq (null css) (null path))
        (error "Stylesheet ~S needs exactly one of :css and :path." name))
      (append (list name :layer (cond ((null layer) nil)
                                      ((eq layer :theme) :theme)
                                      (t (%dom-word layer "Stylesheet :layer"))))
              (if css
                  (list :css (%dom-string css (%dom-limit :sheet) "Stylesheet :css"))
                  (list :path (%dom-string path (%dom-limit :path) "Stylesheet :path" nil)))))))

(defun stylesheet (name &key layer css path)
  "Own the stylesheet NAME in this extension: CSS text, or the file at PATH
relative to the extension's directory. Its rules
sit in the author origin, in the @layer LAYER when one is named (layers order
by first appearance, unlayered rules win), or with :LAYER :THEME in the theme
origin over the built-in tokens. Unmounting the extension removes it."
  (%effect :stylesheet (canonical-stylesheet (list name :layer layer :css css :path path))))

(defun %dom-join (strings)
  (format nil "~{~A~^~%~}" strings))

(defmacro define-stylesheet (variable name &rest options-and-css)
  "Define VARIABLE as the STYLESHEET effect NAME: leading :LAYER and :PATH
options, then the CSS as one or more strings, joined by newlines."
  (let ((options nil) (css options-and-css))
    (loop while (and css (keywordp (first css)))
          do (push (pop css) options) (push (pop css) options))
    (setf options (nreverse options))
    `(defparameter ,variable
       (stylesheet ,name ,@options ,@(when css `(:css (%dom-join (list ,@css))))))))

(%define-effect :stylesheet
  (lambda (args effect)
    (%effect :stylesheet (canonical-stylesheet args)))
  (lambda (args) (list :stylesheet (first args)))
  (lambda (m args mounted)
    (setf (getf m :stylesheets)
          (cons (append (list :owner (spec-name (mounted-spec mounted))
                              :source-id (spec-id (mounted-spec mounted))
                              :directory (spec-directory (mounted-spec mounted))
                              :name (first args))
                        (copy-data (rest args)))
                (getf m :stylesheets)))))
