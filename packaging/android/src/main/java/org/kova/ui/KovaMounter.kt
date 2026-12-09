package org.kova.ui

import android.app.Dialog
import android.content.res.ColorStateList
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.os.Handler
import android.os.Looper
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.FrameLayout
import android.widget.ImageView
import androidx.appcompat.view.ContextThemeWrapper
import com.google.android.material.bottomsheet.BottomSheetDialog
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.nio.ByteBuffer
import kotlin.math.roundToInt

internal class KovaMounter(private val owner: KovaView) {
    private val main = Handler(Looper.getMainLooper())
    private val themed = ContextThemeWrapper(owner.context, R.style.KovaMaterial3)
    private val root = PixelLayout(owner.context)
    private val views = mutableMapOf<Int, Node>()
    private var engineGuard = false
    var localGuard: Boolean = false
        set(value) {
            field = value
            editingChanged()
        }

    @Volatile var focused = false
        private set
    @Volatile var marked = false
        private set

    // This mirror contains only relationships and inputs to text preparation.
    // The submitting engine never reads or writes the UI thread's View tree.
    private data class Model(
        val kind: Int, val role: Int, val parent: Int,
        val width: Float = 0f, val border: Float = 0f, val text: MountCommand.Text? = null,
    )
    private val models = mutableMapOf<Int, Model>()
    private val modelChildren = mutableMapOf<Int, Set<Int>>()
    private val inputs = mutableSetOf<Node>()
    private val deferred = mutableSetOf<Node>()
    private val dialogs = mutableSetOf<Node>()

    init { owner.addView(root, FrameLayout.LayoutParams(-1, -1)) }

    @Synchronized
    fun submit(buffer: ByteBuffer) {
        val frame = KovaMountFrame.decode(buffer)
        val delta = mutableMapOf<Int, Model?>()
        val dirtyText = linkedSetOf<Int>()
        val childChanges = mutableMapOf<Int, MutableSet<Int>>()
        fun editChildren(id: Int) = childChanges.getOrPut(id) {
            modelChildren[id]?.toMutableSet() ?: mutableSetOf()
        }
        fun find(id: Int): Model? = if (delta.containsKey(id)) delta[id] else models[id]
        fun get(id: Int) = requireNotNull(find(id)) { "Unknown KAM1 node ID $id" }
        fun update(id: Int, change: (Model) -> Model) { delta[id] = change(get(id)) }
        fun placement(id: Int, parent: Int, before: Int) {
            if (parent != 0) get(parent)
            require(before == 0 || (id != before && get(before).parent == parent))
        }
        for (command in frame.commands) {
            val id = command.id
            when (command) {
                is MountCommand.Create -> {
                    require(find(id) == null) { "Duplicate KAM1 node ID $id" }
                    placement(id, command.parent, command.before)
                    if (command.parent != 0) editChildren(command.parent).add(id)
                    delta[id] = Model(command.kind, command.role, command.parent)
                    dirtyText.remove(id)
                }
                is MountCommand.Move -> {
                    val parent = get(id).parent
                    require(parent == command.parent) { "KAM1 move changes parent" }
                    placement(id, parent, command.before)
                }
                is MountCommand.Remove -> {
                    val parent = get(id).parent
                    if (parent != 0) editChildren(parent).remove(id)
                    val pending = ArrayDeque<Int>()
                    pending.add(id)
                    while (pending.isNotEmpty()) {
                        val child = pending.removeLast()
                        pending.addAll(childChanges[child] ?: modelChildren[child] ?: emptySet())
                        childChanges[child] = mutableSetOf()
                        delta[child] = null
                        dirtyText.remove(child)
                    }
                }
                is MountCommand.Bounds -> {
                    update(id) { it.copy(width = command.width, border = command.border) }
                    dirtyText.add(id)
                }
                is MountCommand.Text -> {
                    update(id) { it.copy(text = command) }
                    dirtyText.add(id)
                }
                is MountCommand.Scroll -> require(get(id).kind in 3..4) { "KAM1 scroll requires a scroll node" }
                else -> get(id)
            }
        }

        val prepared = dirtyText.mapNotNull { id ->
            val model = get(id)
            val text = model.text
            if (model.kind == 1 && model.role != 4 && text != null)
                id to KovaTextMeasure.prepare(text.text, text.token, text.size, model.width - 2 * model.border)
            else null
        }
        check(main.post { replay(frame, prepared) }) { "Android UI looper has stopped" }
        for ((id, model) in delta) {
            if (model == null) models.remove(id) else models[id] = model
        }
        for ((id, children) in childChanges) {
            if (children.isEmpty()) modelChildren.remove(id) else modelChildren[id] = children
        }
    }

    fun view(id: Int): View? = views[id]?.widget
    fun gpu(id: Int): KovaGpuView? = views[id]?.gpu

    private inner class Node(val create: MountCommand.Create) {
        val children = PixelLayout(themed)
        val holder = AffineFrameLayout(themed)
        val widget: View = when {
            create.kind == 5 -> KovaEditText(themed) { text ->
                if (text != null) owner.onInput?.invoke(create.id, text)
                // Run after the InputConnection updates its composing spans.
                editingChanged()
                main.post { editingChanged() }
            }
            create.kind == 3 || create.kind == 4 -> PixelScroll(themed, children)
            create.role == 4 -> Button(themed)
            create.kind == 1 -> KovaLabel(themed)
            create.kind == 2 -> ImageView(themed)
            else -> children
        }
        var gpu: KovaGpuView? = null
        var dialog: Dialog? = null
        var dialogContent: FrameLayout? = null
        var requestedDialog: MountCommand.Dialog? = null
        var pending: MountCommand.Text? = null
        var paint: MountCommand.Paint? = null
        var border = 0f

        init {
            holder.addView(widget, FrameLayout.LayoutParams(-1, -1))
            if (widget !== children && widget !is PixelScroll)
                holder.addView(children, FrameLayout.LayoutParams(-1, -1))
            if (create.name.isNotEmpty()) widget.contentDescription = create.name
            widget.isAccessibilityHeading = create.role == 2
            if (create.role == 12) widget.accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
            if (widget is Button) widget.setOnClickListener { owner.onPress?.invoke(create.id) }
            if (widget is KovaEditText) inputs.add(this)
            repaintLayer(create.flags and 2 != 0)
        }

        fun repaintLayer(enabled: Boolean) {
            holder.setLayerType(if (enabled) View.LAYER_TYPE_HARDWARE else View.LAYER_TYPE_NONE, null)
        }

        fun bounds(bounds: MountCommand.Bounds) {
            holder.layoutParams = PixelLayout.Box(bounds.x.roundToInt(), bounds.y.roundToInt(),
                bounds.width.roundToInt().coerceAtLeast(0), bounds.height.roundToInt().coerceAtLeast(0))
            if (border != bounds.border) {
                border = bounds.border
                (widget as? KovaLabel)?.inset = border
                refreshPaint()
            }
        }

        fun refreshPaint() {
            val style = paint ?: return
            if (style.background != 0 || border > 0 || style.radius > 0) {
                val shape = GradientDrawable().apply {
                    setColor(argb(style.background))
                    cornerRadius = style.radius.coerceAtLeast(0f)
                    setStroke(border.roundToInt().coerceAtLeast(0), argb(style.border))
                }
                holder.background = shape
                if (widget is Button) {
                    val colors = themed.obtainStyledAttributes(intArrayOf(android.R.attr.colorControlHighlight))
                    val ripple = colors.getColorStateList(0) ?: ColorStateList.valueOf(0x20000000)
                    colors.recycle()
                    widget.background = RippleDrawable(ripple, shape.constantState?.newDrawable(), null)
                }
            } else {
                holder.background = null
                if (widget is Button) widget.background = defaultButtonBackground
            }
            holder.elevation = if (style.shadow != 0 || style.backdrop != 0) 4f else 0f
            if (style.shadow != 0) {
                holder.outlineAmbientShadowColor = argb(style.shadow)
                holder.outlineSpotShadowColor = argb(style.shadow)
            }
            val ink = style.color.takeIf { it != 0 }?.let(::argb)
            when (widget) {
                is KovaLabel -> { widget.ink = ink; widget.invalidate() }
                is KovaEditText -> widget.setTextColor(ink ?: defaultInputColors.defaultColor)
                is Button -> widget.setTextColor(ink ?: defaultButtonColors.defaultColor)
            }
        }

        fun text(command: MountCommand.Text) {
            when (widget) {
                is KovaEditText -> {
                    if (engineGuard || localGuard || widget.hasFocus() || widget.marked) {
                        pending = command
                        deferred.add(this)
                    } else widget.applyText(command)
                }
                is KovaLabel -> if (create.name.isEmpty()) widget.contentDescription = command.text
                is Button -> widget.text = command.text
            }
        }

        fun flush() {
            val input = widget as KovaEditText
            if (!input.hasFocus() && !input.marked) {
                pending?.let(input::applyText)
                pending = null
                deferred.remove(this)
            }
        }

        fun closeDialog() {
            val shown = dialog ?: return
            dialog = null
            dialogs.remove(this)
            dialogContent?.removeView(children)
            dialogContent = null
            if (widget is PixelScroll) widget.restoreContent()
            else holder.addView(children, FrameLayout.LayoutParams(-1, -1))
            shown.setOnDismissListener(null)
            shown.dismiss()
        }

        fun showDialog(command: MountCommand.Dialog) {
            if (command.mode == 0) requestedDialog = null
            else requestedDialog = command
            closeDialog()
            if (command.mode == 0 || !owner.isAttachedToWindow) return
            presentDialog(command)
        }

        fun restoreDialog() {
            val command = requestedDialog ?: return
            if (owner.isAttachedToWindow) presentDialog(command)
        }

        private fun presentDialog(command: MountCommand.Dialog) {
            closeDialog()
            val content = FrameLayout(themed)
            (children.parent as? ViewGroup)?.removeView(children)
            content.addView(children)
            content.minimumWidth = holder.layoutParams.width
            content.minimumHeight = holder.layoutParams.height
            val shown = if (command.mode == 1) {
                MaterialAlertDialogBuilder(themed).setTitle(command.title).setView(content).create()
            } else {
                content.contentDescription = command.title
                BottomSheetDialog(themed).apply { setContentView(content) }
            }
            dialog = shown
            dialogContent = content
            dialogs.add(this)
            shown.setOnDismissListener {
                if (dialog === shown) {
                    requestedDialog = null
                    closeDialog()
                }
            }
            try {
                shown.show()
            } catch (_: android.view.WindowManager.BadTokenException) {
                closeDialog()
            }
        }

        fun setGpu(attached: Boolean) {
            if (attached && gpu == null) {
                gpu = KovaGpuView(themed).also { holder.addView(it, 0, FrameLayout.LayoutParams(-1, -1)) }
            } else if (!attached) {
                gpu?.let(holder::removeView)
                gpu = null
            }
        }
    }

    private val defaultInputColors by lazy { android.widget.EditText(themed).textColors }
    private val defaultButtonColors by lazy { Button(themed).textColors }
    private val defaultButtonBackground get() = Button(themed).background

    private fun insert(node: Node, parent: Int, before: Int) {
        val container = if (parent == 0) root else views.getValue(parent).children
        val index = if (before == 0) -1 else container.indexOfChild(views.getValue(before).holder)
        container.addView(node.holder, index)
    }

    private fun remove(id: Int) {
        val subtree = views.getValue(id)
        val retired = ArrayDeque<Node>()
        retired.add(subtree)
        while (retired.isNotEmpty()) {
            val node = retired.removeLast()
            for (index in 0 until node.children.childCount) {
                val child = node.children.getChildAt(index)
                (child.tag as? Node)?.let(retired::add)
            }
            views.remove(node.create.id)
            deferred.remove(node)
            inputs.remove(node)
            node.requestedDialog = null
            node.closeDialog()
        }
        (subtree.holder.parent as? ViewGroup)?.removeView(subtree.holder)
    }

    private fun replay(frame: KovaMountFrame, prepared: List<Pair<Int, KovaTextMeasure.Prepared>>) {
        engineGuard = frame.guard
        for (command in frame.commands) {
            val id = command.id
            when (command) {
                is MountCommand.Create -> {
                    val node = Node(command)
                    node.holder.tag = node
                    views[id] = node
                    insert(node, command.parent, command.before)
                }
                is MountCommand.Remove -> remove(id)
                is MountCommand.Move -> {
                    val holder = views.getValue(id).holder
                    (holder.parent as PixelLayout).moveChild(holder, views[command.before]?.holder)
                }
                is MountCommand.Composite -> views.getValue(id).apply {
                    holder.applyAffine(command.matrix)
                    holder.alpha = command.opacity.coerceIn(0f, 1f)
                    (widget as? PixelScroll)?.target(command.scrollX, command.scrollY, false)
                }
                is MountCommand.Paint -> views.getValue(id).apply { paint = command; refreshPaint() }
                is MountCommand.Bounds -> views.getValue(id).bounds(command)
                is MountCommand.Text -> views.getValue(id).text(command)
                is MountCommand.Repaint -> views.getValue(id).repaintLayer(command.enabled)
                is MountCommand.Scroll ->
                    (views.getValue(id).widget as PixelScroll).target(command.x, command.y, command.resync)
                is MountCommand.Dialog -> views.getValue(id).showDialog(command)
                is MountCommand.Gpu -> views.getValue(id).setGpu(command.attached)
            }
        }
        for ((id, layout) in prepared) {
            (views.getValue(id).widget as? KovaLabel)?.apply {
                this.prepared = layout
                invalidate()
            }
        }
        editingChanged()
    }

    fun closeDialogs() {
        for (node in dialogs.toList()) node.closeDialog()
    }

    fun restoreDialogs() {
        for (node in views.values.toList()) node.restoreDialog()
    }

    fun editingChanged() {
        focused = inputs.any { it.widget.hasFocus() }
        marked = inputs.any { (it.widget as KovaEditText).marked }
        if (!engineGuard && !localGuard) deferred.toList().forEach(Node::flush)
    }

    private fun argb(rgba: Int) = (rgba ushr 8) or (rgba shl 24)
}
