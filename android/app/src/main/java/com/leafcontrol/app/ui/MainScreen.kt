package com.leafcontrol.app.ui

import android.content.Intent
import android.content.Context
import android.net.Uri
import android.widget.Toast
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.spring
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.LocalIndication
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.drawscope.clipRect
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.PagerDefaults
import androidx.compose.foundation.pager.PagerSnapDistance
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AcUnit
import androidx.compose.material.icons.outlined.BatteryChargingFull
import androidx.compose.material.icons.outlined.Bolt
import androidx.compose.material.icons.outlined.ChevronRight
import androidx.compose.material.icons.outlined.Delete
import androidx.compose.material.icons.outlined.DirectionsCar
import androidx.compose.material.icons.outlined.Language
import androidx.compose.material.icons.outlined.FileDownload
import androidx.compose.material.icons.outlined.Home
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.outlined.Lightbulb
import androidx.compose.material.icons.outlined.Lock
import androidx.compose.material.icons.outlined.LockOpen
import androidx.compose.material.icons.outlined.MoreHoriz
import androidx.compose.material.icons.outlined.PowerSettingsNew
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Route
import androidx.compose.material.icons.outlined.Settings
import androidx.compose.material.icons.outlined.Speed
import androidx.compose.material.icons.outlined.SystemUpdate
import androidx.compose.material.icons.outlined.Thermostat
import androidx.compose.material.icons.outlined.VolumeUp
import androidx.compose.material.icons.outlined.Wifi
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Slider
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalHapticFeedback
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.leafcontrol.app.BuildConfig
import com.leafcontrol.app.BoardSettingsActivity
import com.leafcontrol.app.BoardUpdateActivity
import com.leafcontrol.app.CsvWriter
import com.leafcontrol.app.R
import com.leafcontrol.app.SettingsActivity
import com.leafcontrol.app.data.Charge
import com.leafcontrol.app.data.LeafRepo
import com.leafcontrol.app.data.LeafState
import com.leafcontrol.app.data.Settings
import com.leafcontrol.app.data.Trip
import com.leafcontrol.app.net.ServerApi
import kotlinx.coroutines.launch
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.time.Instant
import java.time.ZoneId
import java.time.LocalDateTime
import java.time.format.DateTimeFormatter
import org.json.JSONObject
import kotlinx.coroutines.delay

private val dateFmt = SimpleDateFormat("dd MMM, HH:mm", Locale("ru"))
private val online = Color(0xFF34C759)

private data class TabItem(val label: String, val icon: ImageVector)

private val tabs = listOf(
    TabItem("Гараж", Icons.Outlined.Home),
    TabItem("Дистанция", Icons.Outlined.Bolt),
    TabItem("Состояние", Icons.Outlined.Speed),
    TabItem("Зарядки", Icons.Outlined.BatteryChargingFull),
    TabItem("Поездки", Icons.Outlined.Route),
    TabItem("Ещё", Icons.Outlined.MoreHoriz),
)

private val newTabs = listOf(
    TabItem("Главная", Icons.Outlined.Home),
    TabItem("Управление", Icons.Outlined.AcUnit),
    TabItem("История", Icons.Outlined.Route),
    TabItem("Ещё", Icons.Outlined.MoreHoriz),
)

/**
 * Точка входа UI. Оба дизайна живут рядом и работают с одним и тем же
 * [LeafViewModel], поэтому переключение не влияет на данные и команды.
 */
@Composable
fun MainScreen(vm: LeafViewModel = viewModel()) {
    when (rememberUiDesign()) {
        "new" -> NewShell(vm)
        else -> ClassicShell(vm)
    }
}

/**
 * Настройки открываются отдельной Activity, поэтому SharedPreferences надо
 * перечитывать при возврате на экран — иначе новый дизайн появится только
 * после перезапуска приложения.
 */
@Composable
private fun rememberUiDesign(): String {
    var design by remember { mutableStateOf(Settings.uiDesign) }
    val owner = androidx.lifecycle.compose.LocalLifecycleOwner.current
    DisposableEffect(owner) {
        val observer = androidx.lifecycle.LifecycleEventObserver { _, event ->
            if (event == androidx.lifecycle.Lifecycle.Event.ON_RESUME) design = Settings.uiDesign
        }
        owner.lifecycle.addObserver(observer)
        onDispose { owner.lifecycle.removeObserver(observer) }
    }
    return design
}

/** Классический дизайн: те же вкладки, что были до 1.66. */
@Composable
private fun ClassicShell(vm: LeafViewModel) {
    val state by vm.state.collectAsStateWithLifecycle()
    val trips by vm.trips.collectAsStateWithLifecycle()
    val charges by vm.charges.collectAsStateWithLifecycle()
    val snack = remember { SnackbarHostState() }
    val pager = rememberPagerState(pageCount = { tabs.size })
    val scope = rememberCoroutineScope()

    LaunchedEffect(Unit) {
        vm.message.collect { msg ->
            if (msg != null) {
                snack.showSnackbar(msg)
                vm.message.value = null
            }
        }
    }

    Box(Modifier.fillMaxSize().background(MaterialTheme.colorScheme.background)) {
        Column(
            Modifier
                .fillMaxSize()
                .statusBarsPadding()
                .navigationBarsPadding()
        ) {
            LeafTopBar(state) { vm.refresh() }
            Box(Modifier.weight(1f).fillMaxWidth()) {
                HorizontalPager(
                    state = pager,
                    modifier = Modifier.fillMaxSize(),
                    beyondViewportPageCount = 1,
                    flingBehavior = PagerDefaults.flingBehavior(
                        state = pager,
                        pagerSnapDistance = PagerSnapDistance.atMost(1),
                        snapPositionalThreshold = 0.2f,
                    ),
                ) { page ->
                    when (page) {
                        0 -> GarageScreen(
                            state = state,
                            onCommand = vm::command,
                            onOpenTab = { scope.launch { pager.animateScrollToPage(it) } },
                            onSettings = { vm.openSettings() },
                        )
                        1 -> DistanceScreen(state, vm::command)
                        2 -> StateScreen(state)
                        3 -> HistoryScreen(
                            charges = charges,
                            mode = 0,
                            onClear = { vm.clearHistory(true) },
                            onExport = { exportCharges(vm, charges) },
                            onExcel = { scope.launch { exportExcelWorkbook(vm) } },
                            onDeleteCharge = vm::deleteCharge,
                        )
                        else -> if (page == 4) {
                            HistoryScreen(
                                trips = trips.filter { it.reason != "climate" },
                                mode = 1,
                                onClear = { vm.clearHistory(false) },
                                onExport = { exportTrips(vm, trips) },
                                onExcel = { scope.launch { exportExcelWorkbook(vm) } },
                                onDeleteTrip = vm::deleteTrip,
                            )
                        } else {
                            MoreScreen(
                                state = state,
                                trips = trips,
                                charges = charges,
                                onSettings = { vm.openSettings() },
                                onCheckUpdate = { vm.checkUpdate() },
                            )
                        }
                    }
                }
            }
            LeafBottomBar(pager.currentPage) { index ->
                scope.launch { pager.animateScrollToPage(index) }
            }
        }
        SnackbarHost(
            hostState = snack,
            modifier = Modifier.align(Alignment.BottomCenter).padding(bottom = 76.dp),
        )
    }
}

@Composable
private fun LeafTopBar(state: LeafState, onRefresh: () -> Unit) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    var devMenu by remember { mutableStateOf(false) }
    var devList by remember {
        mutableStateOf<List<com.leafcontrol.app.net.ServerApi.DeviceRef>>(emptyList())
    }
    Row(
        Modifier
            .fillMaxWidth()
            .height(64.dp)
            .background(MaterialTheme.colorScheme.surface)
            .padding(horizontal = 16.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        LeafLogo(Modifier.size(28.dp), MaterialTheme.colorScheme.onSurface)
        Spacer(Modifier.width(10.dp))
        Text(
            "Leaf Control",
            fontSize = 18.sp,
            letterSpacing = 0.6.sp,
            color = MaterialTheme.colorScheme.onSurface,
        )
        Spacer(Modifier.width(8.dp))
        // Переключатель машин прямо в шапке: имя текущей + список плат аккаунта.
        Box {
            Row(
                Modifier
                    .clickable {
                        devMenu = true
                        scope.launch {
                            devList = com.leafcontrol.app.net.ServerApi.devices(ctx)
                        }
                    }
                    .padding(horizontal = 6.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    state.board.ifBlank { "Машина" },
                    fontSize = 13.sp,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    " ▾",
                    fontSize = 12.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            DropdownMenu(expanded = devMenu, onDismissRequest = { devMenu = false }) {
                devList.forEach { d ->
                    DropdownMenuItem(
                        text = {
                            Column {
                                Text(d.name.ifBlank { d.login }, fontSize = 14.sp)
                                Text(
                                    (if (d.online) "на связи" else "офлайн") +
                                        (if (d.fw.isNotBlank()) " · " + d.fw else ""),
                                    fontSize = 11.sp,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        },
                        onClick = {
                            devMenu = false
                            Settings.serverDevice = d.id
                            scope.launch {
                                com.leafcontrol.app.net.ServerApi.selectDevice(ctx, d.id)
                                com.leafcontrol.app.service.LeafMonitorService.reload(ctx)
                            }
                        },
                    )
                }
                if (devList.isEmpty()) {
                    DropdownMenuItem(
                        text = { Text("Нет машин", fontSize = 13.sp) },
                        onClick = { devMenu = false },
                    )
                }
            }
        }
        Spacer(Modifier.weight(1f))
        IconButton(onClick = onRefresh) {
            Icon(
                Icons.Outlined.Refresh,
                contentDescription = "Обновить",
                tint = MaterialTheme.colorScheme.onSurface,
            )
        }
        Box(
            Modifier
                .size(8.dp)
                .background(if (state.connected) online else MaterialTheme.colorScheme.error, CircleShape)
        )
        Spacer(Modifier.width(6.dp))
        Text(
            if (state.connected) "ONLINE" else "OFFLINE",
            fontSize = 9.sp,
            letterSpacing = 1.2.sp,
            color = if (state.connected) online else MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun LeafLogo(modifier: Modifier, color: Color) {
    // Знак берётся из исходного логотипа владельца: чёрный для светлой темы,
    // белый — для тёмной. Только масштабирование, линии не редактируются.
    Image(
        painter = painterResource(
            if (isSystemInDarkTheme()) R.drawable.logo_mark_dark else R.drawable.logo_mark_light
        ),
        contentDescription = null,
        modifier = modifier,
    )
}

/**
 * Новый дизайн: нижняя навигация из четырёх вкладок, внутри — дашборд и
 * существующие экраны. Ничего не переписано заново: «Управление», «История» и
 * «Ещё» — это те же composable, что и в классическом дизайне.
 */
@Composable
private fun NewShell(vm: LeafViewModel) {
    val state by vm.state.collectAsStateWithLifecycle()
    val trips by vm.trips.collectAsStateWithLifecycle()
    val charges by vm.charges.collectAsStateWithLifecycle()
    val snack = remember { SnackbarHostState() }
    var tab by remember { mutableIntStateOf(0) }
    val onRefresh = {
        vm.command("refresh")
        vm.refresh()
    }

    LaunchedEffect(Unit) {
        vm.message.collect { msg ->
            if (msg != null) {
                snack.showSnackbar(msg)
                vm.message.value = null
            }
        }
    }

    Box(Modifier.fillMaxSize().background(MaterialTheme.colorScheme.background)) {
        Column(
            Modifier
                .fillMaxSize()
                .statusBarsPadding()
                .navigationBarsPadding()
        ) {
            NewTopBar(
                title = newTabs[tab.coerceIn(0, newTabs.lastIndex)].label,
                state = state,
                onRefresh = onRefresh,
            )
            Box(Modifier.weight(1f).fillMaxWidth()) {
                when (tab) {
                    0 -> NewDashboard(state = state, onCommand = vm::command, onRefresh = onRefresh)
                    1 -> DistanceScreen(state, vm::command)
                    2 -> NewHistoryScreen(trips, charges, vm)
                    else -> MoreScreen(
                        state = state,
                        trips = trips,
                        charges = charges,
                        onSettings = { vm.openSettings() },
                        onCheckUpdate = { vm.checkUpdate() },
                    )
                }
            }
            NewBottomBar(tab.coerceIn(0, newTabs.lastIndex)) { tab = it }
        }
        SnackbarHost(
            hostState = snack,
            modifier = Modifier.align(Alignment.BottomCenter).padding(bottom = 76.dp),
        )
    }
}

@Composable
private fun NewTopBar(title: String, state: LeafState, onRefresh: () -> Unit) {
    Row(
        Modifier
            .fillMaxWidth()
            .height(56.dp)
            .background(MaterialTheme.colorScheme.surface)
            .padding(start = 16.dp, end = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            title,
            fontSize = 17.sp,
            fontWeight = FontWeight.SemiBold,
            color = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier.weight(1f),
        )
        Box(
            Modifier
                .size(7.dp)
                .background(if (state.connected) online else Color(0xFFE05A5A), CircleShape)
        )
        Spacer(Modifier.width(5.dp))
        Text(
            if (state.connected) "на связи" else "нет связи",
            fontSize = 11.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        IconButton(onClick = { onRefresh() }) {
            Icon(
                Icons.Outlined.Refresh,
                contentDescription = "Обновить",
                tint = MaterialTheme.colorScheme.primary,
            )
        }
    }
}

@Composable
private fun NewBottomBar(selected: Int, onSelect: (Int) -> Unit) {
    val outline = MaterialTheme.colorScheme.outline
    Row(
        Modifier
            .fillMaxWidth()
            .height(64.dp)
            .background(MaterialTheme.colorScheme.surface)
            .drawBehind {
                drawLine(outline, Offset(0f, 0f), Offset(size.width, 0f), 1.dp.toPx())
            }
    ) {
        newTabs.forEachIndexed { index, tab ->
            val active = selected == index
            val interaction = remember { MutableInteractionSource() }
            Column(
                Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .padding(horizontal = 3.dp, vertical = 4.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .background(
                        if (active) MaterialTheme.colorScheme.primary.copy(alpha = 0.14f)
                        else Color.Transparent
                    )
                    .pressable(interaction) { onSelect(index) },
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.Center,
            ) {
                Icon(
                    tab.icon,
                    contentDescription = tab.label,
                    modifier = Modifier.size(22.dp),
                    tint = if (active) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(3.dp))
                Text(
                    tab.label,
                    fontSize = 9.sp,
                    color = if (active) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

/** История в новом дизайне: тот же список, но с переключателем зарядок/поездок. */
@Composable
private fun NewHistoryScreen(trips: List<Trip>, charges: List<Charge>, vm: LeafViewModel) {
    var tab by remember { mutableIntStateOf(0) } // 0=charges, 1=trips, 2=climate
    val scope = rememberCoroutineScope()
    val tripItems = remember(trips) { trips.filter { it.reason != "climate" } }
    val climateItems = remember(trips) { trips.filter { it.reason == "climate" } }
    Column(Modifier.fillMaxSize()) {
        Row(
            Modifier
                .fillMaxWidth()
                .padding(horizontal = 16.dp, vertical = 8.dp),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            listOf(
                0 to "Зарядки",
                1 to "Поездки",
                2 to "Климат",
            ).forEach { (value, label) ->
                FilterChip(
                    selected = tab == value,
                    onClick = { tab = value },
                    label = { Text(label, fontSize = 12.sp) },
                )
            }
        }
        Box(Modifier.weight(1f)) {
            HistoryScreen(
                trips = if (tab == 2) climateItems else tripItems,
                charges = charges,
                mode = tab,
                onClear = { vm.clearHistoryScope(when (tab) { 0 -> "charges"; 2 -> "climate"; else -> "trips" }) },
                onExport = {
                    when (tab) {
                        0 -> exportCharges(vm, charges)
                        2 -> exportTrips(vm, climateItems)
                        else -> exportTrips(vm, tripItems)
                    }
                },
                onExcel = { scope.launch { exportExcelWorkbook(vm) } },
                onDeleteTrip = vm::deleteTrip,
                onDeleteCharge = vm::deleteCharge,
            )
        }
    }
}

@Composable
private fun LeafBottomBar(selected: Int, onSelect: (Int) -> Unit) {
    val outline = MaterialTheme.colorScheme.outline
    Row(
        Modifier
            .fillMaxWidth()
            .height(64.dp)
            .background(MaterialTheme.colorScheme.surface)
            .drawBehind {
                drawLine(
                    outline,
                    Offset(0f, 0f),
                    Offset(size.width, 0f),
                    1.dp.toPx(),
                )
            }
    ) {
        tabs.forEachIndexed { index, tab ->
            val active = selected == index
            val interaction = remember { MutableInteractionSource() }
            Column(
                Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .padding(horizontal = 3.dp, vertical = 4.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .background(
                        if (active) MaterialTheme.colorScheme.primary.copy(alpha = 0.14f)
                        else Color.Transparent
                    )
                    .pressable(interaction) { onSelect(index) },
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.Center,
            ) {
                Icon(
                    tab.icon,
                    contentDescription = tab.label,
                    modifier = Modifier.size(22.dp),
                    tint = if (active) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(3.dp))
                Text(
                    tab.label,
                    fontSize = 9.sp,
                    color = if (active) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun GarageScreen(
    state: LeafState,
    onCommand: (String, Double, Int) -> Unit,
    onOpenTab: (Int) -> Unit,
    onSettings: () -> Unit,
) {
    val list = rememberLazyListState()
    LazyColumn(
        state = list,
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        item {
            Surface(
                shape = RoundedCornerShape(14.dp),
                color = MaterialTheme.colorScheme.surface,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(Modifier.padding(12.dp), horizontalAlignment = Alignment.CenterHorizontally) {
                    CarStage(state)
                    Text(
                        "NISSAN LEAF",
                        modifier = Modifier.padding(top = 8.dp),
                        fontSize = 15.sp,
                        letterSpacing = 1.sp,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                }
            }
        }
        item { SocCard(state, onCommand) }
        item { QuickActions(state, onCommand) }
        item { SectionTitle("ФУНКЦИИ") }
        item {
            Surface(
                shape = RoundedCornerShape(12.dp),
                color = MaterialTheme.colorScheme.surface,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column {
                    FunctionRow(
                        Icons.Outlined.DirectionsCar,
                        "Состояние авто",
                        "Батарея ${pct(state.soc)} · ${if (state.hvac) "климат включён" else "климат выключен"}",
                    ) { onOpenTab(2) }
                    FunctionDivider()
                    FunctionRow(
                        Icons.Outlined.BatteryChargingFull,
                        "Зарядка",
                        "${chargerRu(state)} · ${fmt(state.power, 1)} кВт",
                    ) { onOpenTab(1) }
                    FunctionDivider()
                    FunctionRow(
                        Icons.Outlined.Route,
                        "Поездки",
                        "История поездок и зарядок",
                    ) { onOpenTab(4) }
                    FunctionDivider()
                    FunctionRow(
                        Icons.Outlined.Settings,
                        "Настройки",
                        "Уведомления, связь и обновления",
                        onSettings,
                    )
                }
            }
        }
        item { Spacer(Modifier.height(4.dp)) }
    }
}

@Composable
private fun CarStage(state: LeafState) {
    var wheelFrame by remember { mutableIntStateOf(4) }
    val moving = state.on == 1 && !state.charging
    LaunchedEffect(moving) {
        if (!moving) {
            wheelFrame = 4
            return@LaunchedEffect
        }
        while (true) {
            delay(140)
            // Same rotation direction as the web design: frames 4 -> 1.
            wheelFrame = if (wheelFrame > 1) wheelFrame - 1 else 4
        }
    }
    Box(Modifier.fillMaxWidth().height(180.dp)) {
        Image(
            painterResource(R.drawable.car_leaf),
            contentDescription = "Nissan Leaf",
            contentScale = ContentScale.Fit,
            modifier = Modifier.fillMaxSize(),
        )
        if (state.lights && state.lastUpdateMs > 0) {
            Image(
                painterResource(R.drawable.car_lights),
                contentDescription = null,
                contentScale = ContentScale.Fit,
                modifier = Modifier.fillMaxSize(),
            )
        }
        // The cable is drawn whenever the connector is plugged: an active
        // charge, a finished one (charger=done) or a scheduled wait (wait).
        // "charging" alone hid the plug when the session ended but the cable
        // stayed in the socket.
        val plugged = state.charging || state.charger == "done" || state.charger == "wait"
        if (plugged && state.lastUpdateMs > 0) {
            Image(
                painterResource(R.drawable.car_cable),
                contentDescription = null,
                contentScale = ContentScale.Fit,
                modifier = Modifier.fillMaxSize(),
            )
        }
        if (moving) {
            val wheel = when (wheelFrame) {
                0 -> R.drawable.car_wheel1
                1 -> R.drawable.car_wheel2
                2 -> R.drawable.car_wheel3
                else -> R.drawable.car_wheel4
            }
            Image(
                painterResource(wheel),
                contentDescription = null,
                contentScale = ContentScale.Fit,
                modifier = Modifier.fillMaxSize(),
            )
        }
    }
}

@Composable
private fun SocCard(state: LeafState, onCommand: (String, Double, Int) -> Unit) {
    Surface(
        shape = RoundedCornerShape(14.dp),
        color = MaterialTheme.colorScheme.surface,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(Modifier.padding(16.dp)) {
            Box(
                Modifier
                    .width(26.dp)
                    .height(1.dp)
                    .background(MaterialTheme.colorScheme.primary)
            )
            Spacer(Modifier.height(8.dp))
            Text("Уровень заряда", fontSize = 16.sp, color = MaterialTheme.colorScheme.onSurface)
            Spacer(Modifier.height(12.dp))
            Row(verticalAlignment = Alignment.Bottom) {
                if (state.displayRange != null) {
                    Text("≈", fontSize = 28.sp, color = MaterialTheme.colorScheme.onSurface)
                }
                Text(
                    state.displayRange?.toString() ?: "—",
                    fontSize = 54.sp,
                    fontWeight = FontWeight.Light,
                    letterSpacing = (-1).sp,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    "км",
                    fontSize = 14.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(start = 6.dp, bottom = 10.dp),
                )
            }
            Spacer(Modifier.height(10.dp))
            ChargeBar(state.soc)
            Spacer(Modifier.height(8.dp))
            Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
                Text(
                    if (state.soc >= 0) "${state.soc.toInt()}%" else "—",
                    fontSize = 13.sp,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    chargerRu(state),
                    fontSize = 12.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Spacer(Modifier.height(14.dp))
            HoldAction(
                onTrigger = {
                    onCommand(if (state.charging) "chargeoff" else "charge", 22.0, 15)
                },
                modifier = Modifier.fillMaxWidth().height(46.dp),
                ring = false,
            ) { progress, pressed ->
                Surface(
                    shape = RoundedCornerShape(8.dp),
                    color = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.fillMaxSize(),
                ) {
                    Box(contentAlignment = Alignment.Center) {
                        if (pressed && progress > 0f) {
                            HoldFill(progress, Color.White)
                        }
                        Text(
                            if (state.charging) "Остановить зарядку" else "Начать зарядку",
                            fontSize = 15.sp,
                            color = MaterialTheme.colorScheme.onPrimary,
                        )
                    }
                }
            }
            Text(
                "Удерживайте 1,5 с",
                fontSize = 10.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.align(Alignment.CenterHorizontally).padding(top = 6.dp),
            )
        }
    }
}

@Composable
private fun ChargeBar(soc: Double) {
    val fraction = (soc / 100.0).toFloat().coerceIn(0f, 1f)
    Box(
        Modifier
            .fillMaxWidth()
            .height(10.dp)
            .clip(RoundedCornerShape(5.dp))
            .background(MaterialTheme.colorScheme.surfaceVariant)
    ) {
        Box(
            Modifier
                .fillMaxWidth(fraction)
                .fillMaxHeight()
                .clip(RoundedCornerShape(5.dp))
                .background(MaterialTheme.colorScheme.primary)
        )
    }
}

@Composable
private fun QuickActions(state: LeafState, onCommand: (String, Double, Int) -> Unit) {
    Column(Modifier.fillMaxWidth(), horizontalAlignment = Alignment.CenterHorizontally) {
        Row(
            Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceEvenly,
        ) {
            QuickAction(
                Icons.Outlined.Lightbulb,
                "Вспышка фар",
                state.lights,
                Color(0xFFFFA726),
            ) { onCommand("lights", 22.0, 15) }
            QuickAction(
                if (state.locked == 1) Icons.Outlined.Lock else Icons.Outlined.LockOpen,
                "Двери",
                state.locked == 1,
                MaterialTheme.colorScheme.primary,
            ) { onCommand(if (state.locked == 1) "unlock" else "lock", 22.0, 15) }
            QuickAction(
                Icons.Outlined.AcUnit,
                "Климат",
                state.hvac,
                Color(0xFF34C759),
            ) { onCommand("hvac", 22.0, 15) }
        }
        Text(
            "Удерживайте 1,5 с",
            fontSize = 10.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(top = 6.dp),
        )
    }
}

@Composable
private fun QuickAction(
    icon: ImageVector,
    label: String,
    active: Boolean,
    activeColor: Color,
    onClick: () -> Unit,
) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        HoldAction(
            onTrigger = onClick,
            modifier = Modifier.size(64.dp),
        ) { _, _ ->
            Surface(
                shape = CircleShape,
                color = MaterialTheme.colorScheme.surfaceVariant,
                border = if (active) BorderStroke(1.5.dp, activeColor) else null,
                modifier = Modifier.fillMaxSize(),
            ) {
                Box(contentAlignment = Alignment.Center) {
                    Icon(
                        icon,
                        contentDescription = label,
                        modifier = Modifier.size(28.dp),
                        tint = if (active) activeColor else MaterialTheme.colorScheme.onSurface,
                    )
                }
            }
        }
        Spacer(Modifier.height(8.dp))
        Text(label, fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurface)
    }
}

@Composable
private fun SectionTitle(text: String) {
    Text(
        text,
        fontSize = 11.sp,
        letterSpacing = 1.2.sp,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        modifier = Modifier.padding(start = 4.dp, top = 2.dp),
    )
}

@Composable
private fun FunctionRow(
    icon: ImageVector,
    title: String,
    subtitle: String,
    onClick: () -> Unit,
) {
    val interaction = remember { MutableInteractionSource() }
    Row(
        Modifier
            .fillMaxWidth()
            .pressable(interaction) { onClick() }
            .padding(12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Surface(
            shape = RoundedCornerShape(10.dp),
            color = MaterialTheme.colorScheme.surfaceVariant,
            modifier = Modifier.size(38.dp),
        ) {
            Box(contentAlignment = Alignment.Center) {
                Icon(icon, contentDescription = null, modifier = Modifier.size(20.dp), tint = MaterialTheme.colorScheme.primary)
            }
        }
        Spacer(Modifier.width(12.dp))
        Column(Modifier.weight(1f)) {
            Text(title, fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurface)
            Text(subtitle, fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
        Icon(
            Icons.Outlined.ChevronRight,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun FunctionDivider() {
    androidx.compose.material3.HorizontalDivider(
        color = MaterialTheme.colorScheme.outline,
        thickness = 1.dp,
        modifier = Modifier.padding(start = 62.dp),
    )
}

@Composable
private fun DistanceScreen(state: LeafState, onCommand: (String, Double, Int) -> Unit) {
    var setpoint by rememberSaveable {
        mutableFloatStateOf(if (state.setpoint in 16.0..30.0) state.setpoint.toFloat() else 22f)
    }
    var minutes by remember { mutableIntStateOf(Settings.climateMinutes) }
    var remaining by remember { mutableIntStateOf(0) }
    var total by remember { mutableIntStateOf(0) }
    // Smooth ring: time-based fraction recomputed every 500 ms from the
    // absolute end moment, so the arc depletes evenly across the whole
    // countdown instead of stepping once per minute.
    var ringFrac by remember { mutableFloatStateOf(0f) }
    var endMs by remember { mutableStateOf(0L) }
    LaunchedEffect(state.hvac, state.hvacTimer) {
        if (!state.hvac) {
            remaining = 0
            total = 0
            ringFrac = 0f
            endMs = 0L
            LeafRepo.climateTotalMin = 0
            return@LaunchedEffect
        }
        // The armed duration lives in LeafRepo: it survives navigation and
        // activity recreation. Only re-arm when a longer session starts (or
        // after a process restart), never from the current remaining.
        if (LeafRepo.climateTotalMin < state.hvacTimer || LeafRepo.climateTotalMin <= 0) {
            LeafRepo.climateTotalMin = maxOf(state.hvacTimer, 1)
        }
        total = LeafRepo.climateTotalMin
        // Re-anchor on every fresh board value; between polls the fraction
        // keeps flowing from the wall clock.
        endMs = System.currentTimeMillis() + state.hvacTimer * 60_000L
        val totalMs = total * 60_000L
        while (true) {
            val left = endMs - System.currentTimeMillis()
            if (left <= 0) {
                remaining = 0
                ringFrac = 0f
                break
            }
            remaining = ((left + 59_999L) / 60_000L).toInt()
            ringFrac = (left.toFloat() / totalMs).coerceIn(0f, 1f)
            delay(500)
        }
    }
    val climateRunning = state.fresh() && state.hvac && remaining > 0
    // The countdown lives on the climate button itself now: the ring depletes
    // counter-clockwise from the full duration, the label shows the minutes
    // left (or ∞ when the board runs climate without a timer).
    val climateInfinite = state.fresh() && state.hvac && state.hvacTimer == 0
    val ringFraction = when {
        climateRunning -> ringFrac
        climateInfinite -> 1f
        else -> 0f
    }
    val ringLabel = when {
        climateRunning -> "$remaining мин"
        climateInfinite -> "∞"
        else -> null
    }
    val ringWarn = climateRunning && ringFrac <= 0.2f
    Column(
        Modifier.fillMaxSize().padding(horizontal = 16.dp, vertical = 10.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        Surface(
                shape = RoundedCornerShape(14.dp),
                color = MaterialTheme.colorScheme.surface,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(Modifier.padding(16.dp)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Icon(Icons.Outlined.Thermostat, null, tint = MaterialTheme.colorScheme.primary)
                        Spacer(Modifier.width(8.dp))
                        Text(
                            when {
                                !state.fresh() -> "Климат: нет данных"
                                state.hvac -> "Климат включён"
                                else -> "Климат выключен"
                            },
                            fontSize = 16.sp,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                        Spacer(Modifier.weight(1f))
                        Text(
                            "${setpoint.toInt()} °C",
                            fontSize = 22.sp,
                            fontWeight = FontWeight.Light,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                    }
                    Slider(
                        value = setpoint,
                        onValueChange = { setpoint = it },
                        valueRange = 16f..30f,
                        steps = 13,
                    )
                    Text("Длительность", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    Row(
                        Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        listOf(5, 10, 15, 20, 30, 0).forEach { m ->
                            FilterChip(
                                selected = minutes == m,
                                onClick = {
                                    minutes = m
                                    Settings.climateMinutes = m
                                },
                                label = {
                                    Text(
                                        if (m == 0) "∞" else "$m",
                                        fontSize = 12.sp,
                                        maxLines = 1,
                                    )
                                },
                                modifier = Modifier.weight(1f),
                            )
                        }
                    }
                }
            }
        SectionTitle("КОМАНДЫ")
        CommandPad(state, setpoint, minutes, onCommand, ringFraction, ringLabel, ringWarn)
    }
}

@Composable
private fun CommandPad(
    state: LeafState,
    setpoint: Float,
    minutes: Int,
    onCommand: (String, Double, Int) -> Unit,
    climateRingFraction: Float = 0f,
    climateRingLabel: String? = null,
    climateRingWarn: Boolean = false,
) {
    val timerProgress = climateRingFraction
    Box(Modifier.fillMaxWidth().height(465.dp)) {
        Row(
            Modifier
                .fillMaxWidth()
                .padding(horizontal = 20.dp)
                .align(Alignment.TopCenter),
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            CircleCommand("Сигнал и фары", Icons.Outlined.VolumeUp) {
                onCommand("hornlights", 22.0, 15)
            }
            CircleCommand("Закрыть", Icons.Outlined.Lock) {
                onCommand("lock", 22.0, 15)
            }
        }
        HoldAction(
            onTrigger = { onCommand("hvac", setpoint.toDouble(), minutes) },
            modifier = Modifier
                .size(164.dp)
                .align(Alignment.TopCenter)
                .offset(y = 100.dp),
            idleProgress = timerProgress,
            idleRingColor = if (climateRingWarn) {
                MaterialTheme.colorScheme.error
            } else {
                MaterialTheme.colorScheme.primary
            },
        ) { _, _ ->
            Surface(
                shape = CircleShape,
                color = MaterialTheme.colorScheme.surface,
                border = BorderStroke(1.2.dp, commandBorderColor()),
                modifier = Modifier.fillMaxSize(),
            ) {
                Column(
                    Modifier.fillMaxSize(),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.Center,
                ) {
                    Icon(
                        Icons.Outlined.AcUnit,
                        contentDescription = null,
                        modifier = Modifier.size(44.dp),
                        tint = MaterialTheme.colorScheme.primary,
                    )
                    Spacer(Modifier.height(8.dp))
                    Text(
                        "КЛИМАТ",
                        fontSize = 11.sp,
                        letterSpacing = 1.sp,
                        fontWeight = FontWeight.SemiBold,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    if (climateRingLabel != null) {
                        Text(
                            climateRingLabel,
                            fontSize = 12.sp,
                            fontWeight = FontWeight.Medium,
                            color = if (climateRingWarn) {
                                MaterialTheme.colorScheme.error
                            } else {
                                MaterialTheme.colorScheme.primary
                            },
                        )
                    }
                }
            }
        }
        Row(
            Modifier
                .fillMaxWidth()
                .padding(horizontal = 20.dp)
                .align(Alignment.TopCenter)
                .offset(y = 245.dp),
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            CircleCommand("Вспышка фар", Icons.Outlined.Lightbulb) {
                onCommand("lights", 22.0, 15)
            }
            CircleCommand("Открыть", Icons.Outlined.LockOpen) {
                onCommand("unlock", 22.0, 15)
            }
        }
        Row(
            Modifier
                .fillMaxWidth()
                .align(Alignment.TopCenter)
                .offset(y = 385.dp),
            horizontalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            PillCommand(
                if (state.charging) "Стоп зарядки" else "Зарядка",
                Icons.Outlined.BatteryChargingFull,
                Modifier.weight(1f),
            ) { onCommand(if (state.charging) "chargeoff" else "charge", 22.0, 15) }
            PillCommand(
                "Обновить",
                Icons.Outlined.Refresh,
                Modifier.weight(1f),
                hold = false,
            ) { onCommand("refresh", 22.0, 15) }
        }
        Text(
            "Удерживайте 1,5 с",
            fontSize = 10.sp,
            textAlign = TextAlign.Center,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier
                .align(Alignment.TopCenter)
                .offset(y = 445.dp),
        )
    }
}

@Composable
private fun commandBorderColor(): Color =
    if (isSystemInDarkTheme()) Color(0xFF3F4B59) else Color(0xFFC9D2DC)

@Composable
private fun CircleCommand(label: String, icon: ImageVector, onClick: () -> Unit) {
    HoldAction(
        onTrigger = onClick,
        modifier = Modifier.size(116.dp),
    ) { _, _ ->
        Surface(
            shape = CircleShape,
            color = MaterialTheme.colorScheme.surface,
            border = BorderStroke(1.2.dp, commandBorderColor()),
            modifier = Modifier.fillMaxSize(),
        ) {
            Column(
                Modifier.fillMaxSize().padding(10.dp),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.Center,
            ) {
                Icon(
                    icon,
                    contentDescription = label,
                    modifier = Modifier.size(30.dp),
                    tint = MaterialTheme.colorScheme.onSurface,
                )
                Spacer(Modifier.height(5.dp))
                Text(
                    label.uppercase(),
                    fontSize = 9.sp,
                    lineHeight = 11.sp,
                    textAlign = TextAlign.Center,
                    maxLines = 2,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
        }
    }
}

@Composable
private fun PillCommand(
    label: String,
    icon: ImageVector,
    modifier: Modifier = Modifier,
    hold: Boolean = true,
    onClick: () -> Unit,
) {
    if (!hold) {
        val interaction = remember { MutableInteractionSource() }
        Surface(
            shape = RoundedCornerShape(50),
            color = MaterialTheme.colorScheme.surface,
            border = BorderStroke(1.2.dp, commandBorderColor()),
            modifier = modifier.height(53.dp).pressable(interaction) { onClick() },
        ) {
            Row(
                Modifier.fillMaxSize(),
                horizontalArrangement = Arrangement.Center,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Icon(icon, null, Modifier.size(20.dp), tint = MaterialTheme.colorScheme.primary)
                Spacer(Modifier.width(6.dp))
                Text(label, fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurface)
            }
        }
        return
    }
    HoldAction(
        onTrigger = onClick,
        modifier = modifier.height(53.dp),
        ring = false,
    ) { progress, pressed ->
        Surface(
            shape = RoundedCornerShape(50),
            color = MaterialTheme.colorScheme.surface,
            border = BorderStroke(1.2.dp, commandBorderColor()),
            modifier = Modifier.fillMaxSize(),
        ) {
            Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                if (pressed && progress > 0f) {
                    HoldFill(progress, MaterialTheme.colorScheme.primary)
                }
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Icon(icon, null, Modifier.size(20.dp), tint = MaterialTheme.colorScheme.primary)
                    Spacer(Modifier.width(6.dp))
                    Text(label, fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurface)
                }
            }
        }
    }
}

/** Solid fill with a bright leading edge for a hold button. */
@Composable
private fun BoxScope.HoldFill(progress: Float, color: Color) {
    Box(
        Modifier
            .fillMaxWidth(progress.coerceIn(0f, 1f))
            .fillMaxHeight()
            .background(color.copy(alpha = 0.28f))
    ) {
        Box(
            Modifier
                .align(Alignment.CenterEnd)
                .width(2.dp)
                .fillMaxHeight()
                .background(color)
        )
    }
}

@Composable
private fun StateScreen(state: LeafState) {
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        item {
            Surface(
                shape = RoundedCornerShape(12.dp),
                color = if (state.connected) MaterialTheme.colorScheme.surface else MaterialTheme.colorScheme.surfaceVariant,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(Modifier.padding(14.dp)) {
                    Text(
                        if (state.lastUpdateMs > 0) "Данные от ${dateFmt.format(Date(state.lastUpdateMs))}" + if (!state.connected) " · нет связи" else "" else "Данных пока нет",
                        fontSize = 13.sp,
                        color = if (state.connected) MaterialTheme.colorScheme.onSurface else MaterialTheme.colorScheme.error,
                    )
                    if (state.fw.isNotEmpty()) {
                        Text(state.fw, fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                }
            }
        }
        val metrics = listOf(
            "Заряд" to pct(state.soc),
            "Запас" to (state.displayRange?.let { "$it км" } ?: "—"),
            "Мощность" to "${fmt(state.power, 1)} кВт",
            "Напряжение" to if (state.voltage > 0) "${state.voltage.toInt()} В" else "—",
            "Ток" to "${fmt(state.current, 1)} А",
            "Батарея" to temp(state.batteryTemp),
            "Салон" to temp(state.cabin),
            "Улица" to temp(state.ambient),
            "SOH" to if (state.soh > 0) "${state.soh}%" else "—",
            "Пробег" to if (state.odometer > 0) "${state.odometer} км" else "—",
            "Замки" to when (state.locked) { 0 -> "Открыто"; 1 -> "Закрыто"; else -> "—" },
            "Свет" to if (state.lights) "Включён" else "Выключен",
            "Климат" to if (state.hvac) "Включён" else "Выключен",
            "Зарядка" to chargerRu(state),
            "Wi-Fi" to if (state.wifiRssi != 0) "${state.wifiRssi} dBm" else "—",
            "Модем" to if (state.modem.isNotEmpty()) state.modem else "—",
        )
        metrics.chunked(2).forEach { pair ->
            item {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    pair.forEach { (label, value) ->
                        MetricCard(label, value, Modifier.weight(1f))
                    }
                    if (pair.size == 1) Spacer(Modifier.weight(1f))
                }
            }
        }
        if (state.vin.isNotEmpty()) {
            item { MetricCard("VIN", state.vin, Modifier.fillMaxWidth()) }
        }
        if (state.fwDesc.isNotEmpty()) {
            item { MetricCard("Прошивка", state.fwDesc, Modifier.fillMaxWidth()) }
        }
        item { Spacer(Modifier.height(4.dp)) }
    }
}

@Composable
private fun MetricCard(label: String, value: String, modifier: Modifier = Modifier) {
    Surface(
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surface,
        modifier = modifier,
    ) {
        Column(Modifier.padding(12.dp)) {
            Text(value, fontSize = 17.sp, fontWeight = FontWeight.SemiBold, color = MaterialTheme.colorScheme.onSurface)
            Text(label, fontSize = 10.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
}

@Composable
private fun HistoryScreen(
    trips: List<Trip> = emptyList(),
    charges: List<Charge> = emptyList(),
    mode: Int, // 0=charges,1=trips,2=climate
    onClear: () -> Unit,
    onExport: () -> Unit,
    onExcel: () -> Unit,
    onDeleteTrip: (Trip) -> Unit = {},
    onDeleteCharge: (Charge) -> Unit = {},
) {
    val isCharges = mode == 0
    val isClimate = mode == 2
    val list: List<Any> = if (isCharges) charges else trips
    val count = list.size
    val km = trips.sumOf { it.distKm }
    val kwh = if (isCharges) charges.sumOf { it.energyWh } / 1000.0 else trips.sumOf { it.energyWh } / 1000.0
    val hours = if (isCharges) charges.sumOf { (it.endMs - it.startMs) / 3_600_000.0 } else trips.sumOf { (it.endMs - it.startMs) / 3_600_000.0 }
    val rub = if (isCharges) charges.sumOf { LeafRepo.cost(it) } else trips.sumOf { LeafRepo.cost(it) }
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        item {
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                SummaryCell(
                    "$count",
                    when {
                        isCharges -> "сеансов"
                        isClimate -> "сеансов"
                        else -> "поездок"
                    },
                    Modifier.weight(1f),
                )
                when {
                    isCharges || isClimate -> {
                        SummaryCell(fmt(kwh, 2), "кВт·ч", Modifier.weight(1f))
                        SummaryCell(fmt(hours, 1), "часов", Modifier.weight(1f))
                    }
                    else -> {
                        SummaryCell(fmt(km, 1), "км", Modifier.weight(1f))
                        SummaryCell(fmt(kwh, 2), "кВт·ч", Modifier.weight(1f))
                    }
                }
                // The widest label in the row; a larger share keeps "стоимость"
                // on one line even with a big system font on narrow phones.
                SummaryCell(if (rub > 0.5) "${rub.toInt()} ₽" else "—", "стоимость", Modifier.weight(1.5f))
            }
        }
        item {
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                // Tighter horizontal padding: with maxLines=1 the default 24dp
                // insets clipped "Excel" to "Exce" on narrow phones.
                OutlinedButton(onClick = onExcel, modifier = Modifier.weight(1f),
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 8.dp)) {
                    Icon(Icons.Outlined.FileDownload, null, Modifier.size(16.dp))
                    Spacer(Modifier.width(5.dp))
                    Text("Excel", fontSize = 12.sp, maxLines = 1)
                }
                OutlinedButton(onClick = onExport, modifier = Modifier.weight(1f),
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 8.dp)) {
                    Icon(Icons.Outlined.FileDownload, null, Modifier.size(16.dp))
                    Spacer(Modifier.width(5.dp))
                    Text("CSV", fontSize = 12.sp, maxLines = 1)
                }
                // "Очистить" is the longest label of the three: equal thirds
                // made it fold into "Очисти/ть" on narrow phones, so the clear
                // button takes a larger share and none of the labels may wrap.
                OutlinedButton(onClick = onClear, modifier = Modifier.weight(1.6f),
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 8.dp)) {
                    Icon(Icons.Outlined.Delete, null, Modifier.size(16.dp))
                    Spacer(Modifier.width(5.dp))
                    Text("Очистить", fontSize = 12.sp, maxLines = 1)
                }
            }
        }
        if (list.isEmpty()) {
            item {
                Box(Modifier.fillMaxWidth().padding(40.dp), contentAlignment = Alignment.Center) {
                    Text(
                        when {
                            isCharges -> "Зарядок пока нет"
                            isClimate -> "Записей климата пока нет"
                            else -> "Поездок пока нет"
                        },
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        } else {
            if (isCharges) {
                items(charges.sortedByDescending { it.startMs }) { c -> ChargeCard(c, onDeleteCharge) }
            } else {
                items(trips.sortedByDescending { it.startMs }) { t -> TripCard(t, onDeleteTrip) }
            }
        }
        item { Spacer(Modifier.height(4.dp)) }
    }
}

@Composable
private fun SummaryCell(value: String, label: String, modifier: Modifier = Modifier) {
    Surface(
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surface,
        modifier = modifier,
    ) {
        Column(
            Modifier.padding(vertical = 10.dp, horizontal = 6.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Text(value, fontSize = 16.sp, fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.onSurface, maxLines = 1)
            Text(label, fontSize = 9.sp, color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
    }
}


private data class ChartSeriesDef(val key: String, val label: String, val color: Color)

private val RegenGreen = Color(0xFF34C759)

@Composable
private fun HistoryChart(
    from: Long,
    to: Long,
    points: List<com.leafcontrol.app.net.ServerApi.SamplePoint>,
    defaults: Set<String>,
    charge: Boolean = false,
) {
    val defs = listOfNotNull(
        ChartSeriesDef("kw", "Мощность, кВт", Color(0xFF2E86DE)),
        // На зарядке машина стоит: ряд «Скорость» всегда нулевой и только
        // засоряет легенду графика сеанса зарядки.
        if (charge) null else ChartSeriesDef("spd", "Скорость, км/ч", Color(0xFF34C759)),
        ChartSeriesDef("soc", "Заряд, %", Color(0xFFAF52DE)),
        ChartSeriesDef("batt", "Батарея, °C", Color(0xFFFF9500)),
    )
    // remember без ключей держал старый выбор серий, когда тот же слот
    // переключался с поездки на зарядку: подсвеченные ряды оказывались
    // не из defaults и график пустел.
    var selected by remember(defaults, charge) {
        mutableStateOf(defaults.intersect(defs.map { it.key }.toSet()))
    }
    var probeFrac by remember { mutableStateOf<Float?>(null) }

    fun vals(key: String): List<Pair<Long, Double>> = when (key) {
        "kw" -> points.mapNotNull { p -> p.kw?.let { p.ts to if (charge) kotlin.math.abs(it) else it } }
        "spd" -> points.mapNotNull { p -> p.spd?.let { p.ts to it } }
        "soc" -> points.mapNotNull { p -> p.soc?.let { p.ts to it } }
        else -> points.mapNotNull { p -> p.batt?.takeIf { v -> v > -50 }?.let { p.ts to it } }
    }

    val active = defs.filter { selected.contains(it.key) }
        .map { it to vals(it.key) }
        .filter { it.second.isNotEmpty() }
    val allVals = active.flatMap { it.second.map { p -> p.second } }

    if (active.isEmpty() || allVals.isEmpty()) {
        Text("Нет точек за эту сессию", fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        return
    }

    var yMin = allVals.min()
    var yMax = allVals.max()
    if (yMax - yMin < 1.0) {
        val c = (yMax + yMin) / 2
        yMin = c - 0.5
        yMax = c + 0.5
    }
    val spanY = (yMax - yMin).coerceAtLeast(0.001)
    val spanT = (to - from).coerceAtLeast(1L)
    val gridColor = MaterialTheme.colorScheme.outline
    val crossZero = yMin < 0.0 && yMax > 0.0

    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
            defs.forEach { d ->
                val on = selected.contains(d.key)
                Text(
                    d.label,
                    fontSize = 11.sp,
                    color = if (on) Color.White else MaterialTheme.colorScheme.onSurface,
                    modifier = Modifier
                        .background(
                            if (on) d.color else MaterialTheme.colorScheme.surfaceVariant,
                            RoundedCornerShape(14.dp),
                        )
                        .clickable {
                            selected = if (on) selected - d.key else selected + d.key
                            probeFrac = null
                        }
                        .padding(horizontal = 9.dp, vertical = 5.dp),
                )
            }
        }

        val probeTs = probeFrac?.let { from + (spanT * it).toLong() } ?: to
        val parts = active.mapNotNull { (d, list) ->
            list.minByOrNull { kotlin.math.abs(it.first - probeTs) }
                ?.let { d.label.substringBefore(',') + " " + fmt(it.second, 1) }
        }
        Text(
            timeFmt(probeTs) + (if (parts.isNotEmpty()) " · " + parts.joinToString(" · ") else ""),
            fontSize = 11.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )

        Row(Modifier.fillMaxWidth().height(240.dp)) {
            Column(
                Modifier.width(38.dp).fillMaxHeight(),
                verticalArrangement = Arrangement.SpaceBetween,
                horizontalAlignment = Alignment.End,
            ) {
                Text(fmt(yMax, 1), fontSize = 9.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                Text(fmt(yMin, 1), fontSize = 9.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            Spacer(Modifier.width(4.dp))
            Canvas(
                Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .pointerInput(Unit) {
                        // тянем палец по графику — страница не должна уезжать
                        awaitEachGesture {
                            val down = awaitFirstDown(requireUnconsumed = false)
                            down.consume()
                            probeFrac = (down.position.x / size.width.toFloat()).coerceIn(0f, 1f)
                            var pressed = true
                            while (pressed) {
                                val ev = awaitPointerEvent()
                                val ch = ev.changes.firstOrNull() ?: break
                                if (!ch.pressed) {
                                    pressed = false
                                } else {
                                    probeFrac = (ch.position.x / size.width.toFloat()).coerceIn(0f, 1f)
                                    ch.consume()
                                }
                            }
                        }
                    }
            ) {
                val w = size.width
                val h = size.height
                fun xOf(ts: Long): Float = (((ts - from).toFloat()) / spanT) * w
                fun yOf(v: Double): Float = h - (((v - yMin) / spanY) * h).toFloat()

                for (i in 0..2) {
                    val y = h * i / 2f
                    drawLine(gridColor, Offset(0f, y), Offset(w, y), 1f)
                }
                for (i in 1..3) {
                    val x = w * i / 4f
                    drawLine(gridColor, Offset(x, 0f), Offset(x, h), 1f)
                }

                val yZero = if (crossZero) yOf(0.0) else null
                yZero?.let {
                    drawLine(
                        gridColor, Offset(0f, it), Offset(w, it), 1.5f,
                        pathEffect = androidx.compose.ui.graphics.PathEffect.dashPathEffect(floatArrayOf(8f, 6f)),
                    )
                }

                // сглаживание 1-2-1 для рисования; подписи берём из исходных
                fun smoothed(list: List<Pair<Long, Double>>): List<Double> {
                    val raw = list.map { it.second }
                    val out = raw.toMutableList()
                    for (i in 1 until raw.size - 1) {
                        out[i] = (raw[i - 1] + 2 * raw[i] + raw[i + 1]) / 4.0
                    }
                    return out
                }

                active.forEach { pair ->
                    val d = pair.first
                    val list = pair.second
                    if (list.isEmpty()) return@forEach
                    val sm = smoothed(list)
                    val path = Path()
                    val pts = list.mapIndexed { i, p -> Offset(xOf(p.first), yOf(sm[i])) }
                    path.moveTo(pts.first().x, pts.first().y)
                    for (i in 1 until pts.size - 1) {
                        val mid = Offset((pts[i].x + pts[i + 1].x) / 2f, (pts[i].y + pts[i + 1].y) / 2f)
                        path.quadraticBezierTo(pts[i].x, pts[i].y, mid.x, mid.y)
                    }
                    path.lineTo(pts.last().x, pts.last().y)

                    if (d.key == "kw" && yZero != null) {
                        clipRect(0f, 0f, w, yZero) {
                            drawPath(path, d.color, style = androidx.compose.ui.graphics.drawscope.Stroke(width = 2f))
                        }
                        clipRect(0f, yZero, w, h) {
                            drawPath(path, RegenGreen, style = androidx.compose.ui.graphics.drawscope.Stroke(width = 2f))
                        }
                    } else {
                        drawPath(path, d.color, style = androidx.compose.ui.graphics.drawscope.Stroke(width = 2f))
                    }
                }

                probeFrac?.let { f ->
                    val px = w * f
                    drawLine(gridColor, Offset(px, 0f), Offset(px, h), 1f)
                    active.forEach { pair ->
                        val d = pair.first
                        val list = pair.second
                        if (list.isEmpty()) return@forEach
                        val ts = from + (spanT * f).toLong()
                        val sm = smoothed(list)
                        // интерполяция по времени: кружок едет за пальцем, а не прыгает
                        var v = sm.first()
                        if (ts <= list.first().first) {
                            v = sm.first()
                        } else if (ts >= list.last().first) {
                            v = sm.last()
                        } else {
                            var i = 1
                            while (i < list.size && list[i].first < ts) i++
                            val a = sm[i - 1]
                            val b = sm[i]
                            val span = (list[i].first - list[i - 1].first).coerceAtLeast(1L)
                            val k = ((ts - list[i - 1].first).toDouble() / span.toDouble()).coerceIn(0.0, 1.0)
                            v = a + (b - a) * k
                        }
                        val col = if (d.key == "kw" && v < 0.0) RegenGreen else d.color
                        val c = Offset(px, yOf(v))
                        drawCircle(col, radius = 4f, center = c)
                        drawCircle(Color.White, radius = 2f, center = c)
                    }
                }
            }
        }

        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
            Text(timeFmt(from), fontSize = 10.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            Text(timeFmt((from + to) / 2), fontSize = 10.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            Text(timeFmt(to), fontSize = 10.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
}

@Composable
private fun DeleteSessionDialog(
    title: String,
    subtitle: String,
    onDismiss: () -> Unit,
    onConfirm: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(title) },
        text = { Text(subtitle) },
        confirmButton = {
            TextButton(onClick = { onDismiss(); onConfirm() }) {
                Text("Удалить", color = MaterialTheme.colorScheme.error)
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("Отмена") }
        },
    )
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun TripCard(t: Trip, onDelete: (Trip) -> Unit) {
    val per100 = LeafRepo.tripPer100(t)
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    val haptics = LocalHapticFeedback.current
    var open by remember { mutableStateOf(false) }
    var loading by remember { mutableStateOf(false) }
    var confirmDelete by remember { mutableStateOf(false) }
    var points by remember { mutableStateOf<List<com.leafcontrol.app.net.ServerApi.SamplePoint>>(emptyList()) }
    Surface(
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surface,
        modifier = Modifier.fillMaxWidth().combinedClickable(
            onClick = {
                open = !open
                if (open && points.isEmpty() && !loading) {
                    loading = true
                    scope.launch {
                        points = LeafRepo.chartSamples(ctx, t.startMs / 1000, t.endMs / 1000)
                        loading = false
                    }
                }
            },
            onLongClick = {
                haptics.performHapticFeedback(HapticFeedbackType.LongPress)
                confirmDelete = true
            },
        ),
    ) {
        Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Row(Modifier.fillMaxWidth()) {
                Text((if (t.reason == "climate") "❄ Климат · " else "Поездка · ") + dateFmt.format(Date(t.startMs)), fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurface)
                Spacer(Modifier.weight(1f))
                Text(LeafRepo.fmtDuration(t.endMs - t.startMs), fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            Row(
                Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(12.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                HistoryValue("${fmt(t.distKm, 1)}", "км")
                HistoryValue("${fmt(t.energyWh / 1000.0, 2)}", "кВт·ч")
                if (per100 != null) HistoryValue(fmt(per100, 1), "кВт·ч/100")
                val kmPerKwh = if (t.energyWh > 1.0) t.distKm / (t.energyWh / 1000.0) else null
                if (kmPerKwh != null) HistoryValue(fmt(kmPerKwh, 1), "км/кВт·ч")
            }
            // The price used to sit at the right end of the metric row and got
            // squeezed out of the frame on narrow phones; it now owns the right
            // end of this quiet line while "Заряд" stays on the left.
            val costRub = LeafRepo.cost(t)
            val socTxt = if (t.startSoc != null && t.endSoc != null) "Заряд ${t.startSoc}→${t.endSoc}%" else null
            if (socTxt != null || costRub > 0.5) {
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(socTxt ?: "", fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = 1)
                    if (costRub > 0.5) {
                        Text("стоимость ${costRub.toInt()} ₽", fontSize = 11.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = 1)
                    }
                }
            }
            if (open) {
                Spacer(Modifier.height(8.dp))
                if (loading) {
                    Text("Загружаю точки…", fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                } else {
                    HistoryChart(t.startMs / 1000, t.endMs / 1000, points, setOf("kw", "soc"))
                }
            }
        }
        if (confirmDelete) {
            DeleteSessionDialog(
                title = "Удалить поездку?",
                subtitle = dateFmt.format(Date(t.startMs)) + " · " + fmt(t.distKm, 1) + " км",
                onDismiss = { confirmDelete = false },
                onConfirm = { confirmDelete = false; onDelete(t) },
            )
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun ChargeCard(c: Charge, onDelete: (Charge) -> Unit) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    val haptics = LocalHapticFeedback.current
    var open by remember { mutableStateOf(false) }
    var loading by remember { mutableStateOf(false) }
    var confirmDelete by remember { mutableStateOf(false) }
    var points by remember { mutableStateOf<List<com.leafcontrol.app.net.ServerApi.SamplePoint>>(emptyList()) }
    Surface(
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surface,
        modifier = Modifier.fillMaxWidth().combinedClickable(
            onClick = {
                open = !open
                if (open && points.isEmpty() && !loading) {
                    loading = true
                    scope.launch {
                        points = LeafRepo.chartSamples(ctx, c.startMs / 1000, c.endMs / 1000)
                        loading = false
                    }
                }
            },
            onLongClick = {
                haptics.performHapticFeedback(HapticFeedbackType.LongPress)
                confirmDelete = true
            },
        ),
    ) {
        Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Row(Modifier.fillMaxWidth()) {
                Text(dateFmt.format(Date(c.startMs)), fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurface)
                Spacer(Modifier.weight(1f))
                Text(LeafRepo.fmtDuration(c.endMs - c.startMs), fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            Row(
                Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(12.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                HistoryValue(fmt(c.energyWh / 1000.0, 2), "кВт·ч")
                if (c.startMs > 0 && c.endMs > c.startMs) {
                    val hours = (c.endMs - c.startMs) / 3_600_000.0
                    if (hours > 0.05) HistoryValue(fmt(c.energyWh / 1000.0 / hours, 1), "кВт")
                }
            }
            // Same as the trip card: "Заряд" hugs the left, the full-word price
            // hugs the right, and nothing can be cut off by the row edge.
            val costRub = LeafRepo.cost(c)
            val socTxt = if (c.startSoc != null && c.endSoc != null) "Заряд ${c.startSoc}→${c.endSoc}%" else null
            if (socTxt != null || costRub > 0.5) {
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(socTxt ?: "", fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = 1)
                    if (costRub > 0.5) {
                        Text("стоимость ${costRub.toInt()} ₽", fontSize = 11.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = 1)
                    }
                }
            }
            if (open) {
                Spacer(Modifier.height(8.dp))
                if (loading) {
                    Text("Загружаю точки…", fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                } else {
                    HistoryChart(c.startMs / 1000, c.endMs / 1000, points, setOf("kw", "batt", "soc"), charge = true)
                }
            }
        }
        if (confirmDelete) {
            DeleteSessionDialog(
                title = "Удалить зарядку?",
                subtitle = dateFmt.format(Date(c.startMs)) + " · " + fmt(c.energyWh / 1000.0, 2) + " кВт·ч",
                onDismiss = { confirmDelete = false },
                onConfirm = { confirmDelete = false; onDelete(c) },
            )
        }
    }
}

@Composable
private fun HistoryValue(value: String, label: String) {
    Row(verticalAlignment = Alignment.Bottom) {
        Text(value, fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = MaterialTheme.colorScheme.onSurface)
        Spacer(Modifier.width(3.dp))
        // Narrow phones used to fold labels like "стоимость" into two-three
        // syllable lines; the label must never wrap.
        Text(label, fontSize = 9.sp, color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1, overflow = TextOverflow.Visible)
    }
}

@Composable
private fun MoreScreen(
    state: LeafState,
    trips: List<Trip>,
    charges: List<Charge>,
    onSettings: () -> Unit,
    onCheckUpdate: () -> Unit,
) {
    var showAbout by remember { mutableStateOf(false) }
    var showStatistics by remember { mutableStateOf(false) }
    var showClimatePlan by remember { mutableStateOf(false) }
    var climateTime by remember { mutableStateOf("08:00") }
    var climateMinutes by remember { mutableIntStateOf(15) }
    var climateResult by remember { mutableStateOf("") }
    var climateSchedules by remember { mutableStateOf<List<JSONObject>>(emptyList()) }
    var climateLoading by remember { mutableStateOf(false) }
    var serverStats by remember { mutableStateOf<JSONObject?>(null) }
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    LaunchedEffect(showStatistics) {
        if (showStatistics && Settings.mode != "local") serverStats = ServerApi.statistics(ctx)
    }
    LaunchedEffect(showClimatePlan) {
        if (showClimatePlan && Settings.mode != "local") {
            val schedules = ServerApi.climateSchedules(ctx)
            if (schedules == null) climateResult = "Не удалось загрузить расписание"
            else climateSchedules = (0 until schedules.length()).mapNotNull { schedules.optJSONObject(it) }
                .filter { it.optString("status") == "waiting" }
        }
    }
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        item { SectionTitle("ПРИЛОЖЕНИЕ") }
        item { MoreRow(Icons.Outlined.Speed, "Статистика", "Расход, пробег и разряд после зарядки") { showStatistics = true } }
        item { MoreRow(Icons.Outlined.AcUnit, "Прогреть к времени", "Расписание через сервер") { showClimatePlan = true } }
        item { MoreRow(Icons.Outlined.Settings, "Настройки", "Уведомления, связь, фоновый режим") { onSettings() } }
        item { MoreRow(Icons.Outlined.SystemUpdate, "Проверить обновление", "Версия ${BuildConfig.VERSION_NAME}") { onCheckUpdate() } }
        item { MoreRow(Icons.Outlined.Info, "О приложении", "Возможности и версия") { showAbout = true } }
        item { SectionTitle("ПЛАТА") }
        item {
            MoreRow(Icons.Outlined.Wifi, "Настройки платы", "Wi-Fi, модем, тариф — прямо в приложении") {
                ctx.startActivity(Intent(ctx, BoardSettingsActivity::class.java))
            }
        }
        item {
            MoreRow(Icons.Outlined.SystemUpdate, "Обновление прошивки платы", "Проверка и заливка без браузера") {
                ctx.startActivity(Intent(ctx, BoardUpdateActivity::class.java))
            }
        }
        item {
            MoreRow(Icons.Outlined.Language, "Web-интерфейс платы", "Полная страница платы в браузере") {
                openBoard(ctx, "/")
            }
        }
        item { SectionTitle("ПРИЛОЖЕНИЕ · ДИЗАЙН") }
        item {
            MoreRow(Icons.Outlined.Home, "Классический дизайн", "Переключить и перезапустить экран") {
                if (Settings.uiDesign != "classic") {
                    Settings.uiDesign = "classic"
                    val intent = android.content.Intent(ctx, com.leafcontrol.app.MainActivity::class.java)
                        .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK or
                                  android.content.Intent.FLAG_ACTIVITY_CLEAR_TOP or
                                  Intent.FLAG_ACTIVITY_SINGLE_TOP)
                    ctx.startActivity(intent)
                    (ctx as? android.app.Activity)?.finish()
                } else {
                    android.widget.Toast.makeText(ctx, "Уже классический дизайн", Toast.LENGTH_SHORT).show()
                }
            }
        }
        item { SectionTitle("СВЯЗЬ") }
        item {
            Surface(
                shape = RoundedCornerShape(12.dp),
                color = MaterialTheme.colorScheme.surface,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    val modeLabel = when (Settings.mode) {
                        "local" -> "Локально"
                        "server" -> "Сервер"
                        else -> "Авто"
                    }
                    StatusRow(
                        "Плата",
                        if (state.connected) "на связи" else "нет данных",
                        if (state.connected) true else false,
                    )
                    Text(
                        "Режим: $modeLabel",
                        fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Text(
                        "Плата: ${Settings.localHost}",
                        fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    if (state.fw.isNotEmpty()) {
                        Text(
                            "Прошивка: ${state.fw}",
                            fontSize = 11.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    if (state.uptime > 0) {
                        Text(
                            "Работает: ${state.uptime / 60} мин",
                            fontSize = 11.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
        }
        item { Spacer(Modifier.height(4.dp)) }
    }
    if (showStatistics) {
        AlertDialog(
            onDismissRequest = { showStatistics = false },
            title = { Text("Статистика поездок") },
            text = {
                val zone = ZoneId.systemDefault()
                val byDay = trips.groupBy { Instant.ofEpochMilli(it.endMs).atZone(zone).toLocalDate() }
                    .toSortedMap(reverseOrder()).entries.take(14)
                val ordered = (trips.map { Triple(it.endMs, it, null as Charge?) } +
                    charges.map { Triple(it.endMs, null as Trip?, it) }).sortedBy { it.first }
                val cycles = mutableListOf<String>()
                var startSoc: Int? = null
                var km = 0.0
                var hasTrip = false
                for ((_, trip, charge) in ordered) {
                    if (charge != null) {
                        val before = charge.startSoc
                        if (startSoc != null && before != null && before in 0..100 &&
                            before < startSoc && hasTrip) {
                            cycles += "$startSoc → $before % · ${fmt(km, 1)} км"
                        }
                        startSoc = charge.endSoc?.takeIf { it in 0..100 }
                        km = 0.0
                        hasTrip = false
                    } else if (trip != null && startSoc != null && trip.distKm in 0.01..999.99) {
                        km += trip.distKm
                        hasTrip = true
                    }
                }
                Column(Modifier.heightIn(max = 430.dp).verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    val totalKm = trips.sumOf { it.distKm }
                    val totalKwh = trips.sumOf { it.energyWh } / 1000.0
                    Text("${trips.size} поездок · ${fmt(totalKm, 1)} км · ${fmt(totalKwh, 2)} кВт·ч")
                    if (totalKwh > 0) Text("Средний расход: ${fmt(totalKm / totalKwh, 2)} км/кВт·ч")
                    Text("Пробег и расход по дням", fontWeight = FontWeight.SemiBold)
                    if (byDay.isEmpty()) Text("Нет поездок", color = MaterialTheme.colorScheme.onSurfaceVariant)
                    byDay.forEach { (day, records) ->
                        val dailyKm = records.sumOf { it.distKm }
                        val dailyKwh = records.sumOf { it.energyWh } / 1000.0
                        Text("$day · ${fmt(dailyKm, 1)} км" +
                            if (dailyKwh > 0) " · ${fmt(dailyKm / dailyKwh, 2)} км/кВт·ч" else "")
                    }
                    Text("Разряд после зарядки", fontWeight = FontWeight.SemiBold)
                    if (cycles.isEmpty()) Text("Нет полного цикла с показаниями SOC",
                        color = MaterialTheme.colorScheme.onSurfaceVariant)
                    cycles.takeLast(10).asReversed().forEach { Text(it) }
                    val ambientDays = serverStats?.optJSONArray("per_day")
                    if (ambientDays != null && ambientDays.length() > 0) {
                        Text("Расход и средняя температура за день", fontWeight = FontWeight.SemiBold)
                        for (i in 0 until ambientDays.length()) {
                            val day = ambientDays.optJSONObject(i) ?: continue
                            if (day.isNull("amb") || day.optDouble("kwh", 0.0) <= 0.0) continue
                            Text("${day.optString("date")} · ${fmt(day.optDouble("amb"), 1)} °C · " +
                                "${fmt(day.optDouble("km") / day.optDouble("kwh"), 2)} км/кВт·ч")
                        }
                    }
                    if (Settings.mode == "local") Text("Температурная статистика доступна в режиме сервера.",
                        color = MaterialTheme.colorScheme.onSurfaceVariant, fontSize = 12.sp)
                    Text("Трафик SIM и ёмкость батареи: плата пока не передаёт необходимые данные.",
                        color = MaterialTheme.colorScheme.onSurfaceVariant, fontSize = 12.sp)
                }
            },
            confirmButton = { TextButton(onClick = { showStatistics = false }) { Text("Закрыть") } },
        )
    }
    if (showClimatePlan) {
        AlertDialog(
            onDismissRequest = { showClimatePlan = false },
            title = { Text("Прогреть машину к") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("Время в формате ЧЧ:ММ (местное время телефона)", fontSize = 12.sp)
                    androidx.compose.material3.OutlinedTextField(
                        value = climateTime, onValueChange = { climateTime = it },
                        label = { Text("К какому времени") }, singleLine = true,
                    )
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        listOf(5, 10, 15, 20, 30).forEach { m ->
                            FilterChip(selected = climateMinutes == m,
                                onClick = { climateMinutes = m }, label = { Text("$m") })
                        }
                    }
                    Text("Климат включится за $climateMinutes мин до выбранного времени. " +
                        "Нужна связь платы с сервером в момент запуска.", fontSize = 12.sp)
                    if (climateResult.isNotEmpty()) Text(climateResult, fontSize = 12.sp)
                    climateSchedules.forEach { planned ->
                        val id = planned.optLong("id")
                        val time = runCatching { Instant.ofEpochSecond(planned.optLong("at_ts"))
                            .atZone(ZoneId.systemDefault()).format(DateTimeFormatter.ofPattern("dd.MM HH:mm")) }
                            .getOrDefault("№$id")
                        TextButton(enabled = !climateLoading, onClick = {
                            scope.launch {
                                climateLoading = true
                                val cancelled = ServerApi.cancelClimateSchedule(ctx, id)
                                climateResult = if (cancelled) "Расписание отменено" else "Не удалось отменить расписание"
                                if (cancelled) climateSchedules = climateSchedules.filterNot { it.optLong("id") == id }
                                climateLoading = false
                            }
                        }) { Text("Отключить климат: $time") }
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = {
                    val parsed = runCatching { java.time.LocalTime.parse(climateTime,
                        DateTimeFormatter.ofPattern("HH:mm")) }.getOrNull()
                    if (parsed == null) {
                        climateResult = "Укажите время в формате 08:00"
                    } else if (Settings.mode == "local" || !ServerApi.configured()) {
                        climateResult = "Расписание доступно только при настроенном сервере"
                    } else {
                        val current = LocalDateTime.now()
                        var target = current.toLocalDate().atTime(parsed)
                        if (!target.isAfter(current)) target = target.plusDays(1)
                        var start = target.minusMinutes(climateMinutes.toLong())
                        if (!start.isAfter(current)) start = start.plusDays(1)
                        val epoch = start.atZone(ZoneId.systemDefault()).toEpochSecond()
                        scope.launch {
                            if (ServerApi.scheduleClimate(ctx, epoch, climateMinutes)) {
                                climateResult = "Запланировано: старт ${start.toLocalTime()}"
                                val schedules = ServerApi.climateSchedules(ctx)
                                if (schedules != null) climateSchedules =
                                    (0 until schedules.length()).mapNotNull { schedules.optJSONObject(it) }
                                        .filter { it.optString("status") == "waiting" }
                            } else climateResult = "Не удалось запланировать: проверьте сервер и связь"
                        }
                    }
                }) { Text("Запланировать") }
            },
            dismissButton = { TextButton(onClick = { showClimatePlan = false }) { Text("Закрыть") } },
        )
    }
    if (showAbout) {
        AboutDialog(state, onDismiss = { showAbout = false })
    }
}

@Composable
private fun StatusRow(label: String, value: String, ok: Boolean?) {
    val dot = when (ok) {
        true -> online
        false -> MaterialTheme.colorScheme.error
        null -> MaterialTheme.colorScheme.onSurfaceVariant
    }
    Row(verticalAlignment = Alignment.CenterVertically) {
        Box(Modifier.size(8.dp).background(dot, CircleShape))
        Spacer(Modifier.width(8.dp))
        Text(label, fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurface)
        Spacer(Modifier.weight(1f))
        Text(value, fontSize = 12.sp, color = dot)
    }
}

@Composable
private fun AboutDialog(state: LeafState, onDismiss: () -> Unit) {
    Dialog(onDismissRequest = onDismiss) {
        Surface(
            shape = RoundedCornerShape(18.dp),
            color = MaterialTheme.colorScheme.surface,
        ) {
            Column(
                Modifier
                    .heightIn(max = 620.dp)
                    .padding(20.dp)
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Text("Leaf Control", style = MaterialTheme.typography.headlineSmall)
                Text(
                    "Версия ${BuildConfig.VERSION_NAME}",
                    fontSize = 12.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(4.dp))
                Text("Возможности", style = MaterialTheme.typography.titleMedium)
                Text(
                    "• Управление: климат с таймером 5–30 минут, зарядка вкл/стоп, замки, свет, сигнал\n" +
                        "• Автостановка зарядки на 70–95 % — по проценту приборки, как видит водитель\n" +
                        "• Два режима: через ваш сервер (из любой сети) или напрямую рядом с машиной\n" +
                        "• Несколько машин на аккаунт, переключение в шапке главного экрана\n" +
                        "• Телеметрия: заряд, запас, напряжение, ток, мощность, температуры, SOH, пробег, двери, свет\n" +
                        "• История: поездки (одна запись до выключения машины), зарядки, работа климата; стоимость по тарифу, экспорт CSV\n" +
                        "• Уведомления: зарядка, пистолет, низкий заряд, офлайн, завершение поездки\n" +
                        "• Обновление прошивки платы и самого приложения — с вашего сервера\n" +
                        "• Ярлыки: открыть/закрыть двери, климат вкл/выкл\n" +
                        "• Светлая и тёмная тема, как на телефоне",
                    fontSize = 13.sp,
                    lineHeight = 20.sp,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Spacer(Modifier.height(4.dp))
                Text(
                    "Плата: ${state.board.ifEmpty { "—" }}\n" +
                        "Прошивка: ${state.fw.ifEmpty { "—" }}",
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                OutlinedButton(onClick = onDismiss, modifier = Modifier.fillMaxWidth()) {
                    Text("Закрыть")
                }
            }
        }
    }
}

@Composable
private fun MoreRow(icon: ImageVector, title: String, subtitle: String, onClick: () -> Unit) {
    val interaction = remember { MutableInteractionSource() }
    Surface(
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surface,
        modifier = Modifier.fillMaxWidth().pressable(interaction) { onClick() },
    ) {
        Row(Modifier.padding(14.dp), verticalAlignment = Alignment.CenterVertically) {
            Icon(icon, null, tint = MaterialTheme.colorScheme.primary)
            Spacer(Modifier.width(12.dp))
            Column(Modifier.weight(1f)) {
                Text(title, fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurface)
                Text(subtitle, fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            Icon(Icons.Outlined.ChevronRight, null, tint = MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
}

private fun timeFmt(ts: Long): String =
    java.text.SimpleDateFormat("HH:mm", java.util.Locale.getDefault())
        .format(java.util.Date(ts * 1000L))

private fun pct(v: Double): String = if (v >= 0) "${v.toInt()}%" else "—"

private fun fmt(v: Double, digits: Int): String =
    if (v.isFinite()) String.format(Locale.US, "%.${digits}f", v) else "—"

private fun temp(v: Double): String = if (v > -50) "${fmt(v, 1)} °C" else "—"

private fun chargerRu(s: LeafState): String = when {
    s.charging -> "Заряжается"
    s.charger == "done" -> "Завершено"
    s.charger == "stopped" -> "Прервано"
    s.charger == "wait" -> "Ожидание"
    else -> "Ожидание"
}

private fun exportTrips(vm: LeafViewModel, trips: List<Trip>) {
    val head = listOf("начало", "конец", "минут", "км", "кВт·ч", "кВт·ч/100км", "заряд до", "заряд после", "стоимость")
    val rows = trips.filter { it.endMs > 0 }.sortedBy { it.startMs }.map { t ->
        listOf(
            dateFmt.format(Date(t.startMs)),
            dateFmt.format(Date(t.endMs)),
            ((t.endMs - t.startMs) / 60000).toString(),
            fmt(t.distKm, 2),
            fmt(t.energyWh / 1000.0, 2),
            LeafRepo.tripPer100(t)?.let { fmt(it, 1) } ?: "",
            t.startSoc?.toString() ?: "",
            t.endSoc?.toString() ?: "",
            if (LeafRepo.cost(t) > 0.5) fmt(LeafRepo.cost(t), 0) else "",
        )
    }
    val text = "\ufeff" + (listOf(head) + rows).joinToString("\r\n") { it.joinToString(";") }
    val ok = CsvWriter.save(vm.getApplication(), "leaf-trips.csv", text)
    vm.message.value = if (ok) "CSV сохранён в Загрузки" else "Не удалось сохранить CSV"
}

private fun exportCharges(vm: LeafViewModel, charges: List<Charge>) {
    val head = listOf("начало", "конец", "минут", "кВт·ч", "заряд до", "заряд после", "стоимость")
    val rows = charges.filter { it.endMs > 0 }.sortedBy { it.startMs }.map { c ->
        listOf(
            dateFmt.format(Date(c.startMs)),
            dateFmt.format(Date(c.endMs)),
            ((c.endMs - c.startMs) / 60000).toString(),
            fmt(c.energyWh / 1000.0, 2),
            c.startSoc?.toString() ?: "",
            c.endSoc?.toString() ?: "",
            if (LeafRepo.cost(c) > 0.5) fmt(LeafRepo.cost(c), 0) else "",
        )
    }
    val text = "\ufeff" + (listOf(head) + rows).joinToString("\r\n") { it.joinToString(";") }
    val ok = CsvWriter.save(vm.getApplication(), "leaf-charges.csv", text)
    vm.message.value = if (ok) "CSV сохранён в Загрузки" else "Не удалось сохранить CSV"
}

/** Excel с сервера: обзор, дни, сессии, телеметрия и диаграммы. */
private suspend fun exportExcelWorkbook(vm: LeafViewModel) {
    val ctx: Context = vm.getApplication()
    if (!ServerApi.configured()) {
        vm.message.value = "Excel доступен в режиме «Сервер»"
        return
    }
    vm.message.value = "Собираю Excel на сервере…"
    val data = ServerApi.exportExcel(ctx, 90)
    if (data == null || data.isEmpty()) {
        vm.message.value = "Excel не получен — проверьте вход в аккаунт"
        return
    }
    val mime = "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"
    val saved = CsvWriter.saveBytes(ctx, "leaf-history.xlsx", data, mime)
    if (!saved.ok) {
        vm.message.value = "Не удалось сохранить Excel"
        return
    }
    vm.message.value = "Excel сохранён в Загрузки"
    val uri = saved.uri ?: return
    try {
        ctx.startActivity(
            Intent(Intent.ACTION_VIEW)
                .setDataAndType(uri, mime)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
        )
    } catch (_: Exception) {
        // нет приложения для xlsx — файл всё равно лежит в Загрузках
    }
}

private fun openBoard(ctx: Context, path: String) {
    com.leafcontrol.app.net.LocalApi.ensureLocalHost(ctx)
    val url = "http://${Settings.localHost}:${Settings.localPort}$path"
    try {
        ctx.startActivity(
            Intent(Intent.ACTION_VIEW, Uri.parse(url))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
    } catch (_: Exception) {
        Toast.makeText(ctx, "Не удалось открыть страницу платы", Toast.LENGTH_SHORT).show()
    }
}

/** Press feedback: ripple + slight scale + a light haptic tick. */
@Composable
private fun Modifier.pressable(
    source: MutableInteractionSource,
    onClick: () -> Unit,
): Modifier {
    val pressed by source.collectIsPressedAsState()
    val scale by animateFloatAsState(
        targetValue = if (pressed) 1.03f else 1f,
        animationSpec = spring(stiffness = Spring.StiffnessHigh),
        label = "press",
    )
    val haptic = LocalHapticFeedback.current
    return this
        .graphicsLayer {
            scaleX = scale
            scaleY = scale
        }
        .clickable(
            interactionSource = source,
            indication = LocalIndication.current,
            onClick = {
                haptic.performHapticFeedback(HapticFeedbackType.TextHandleMove)
                onClick()
            },
        )
}

/**
 * Command buttons require a 1.5 s hold. A short tap does nothing; the ring
 * fills while holding, so accidental touches cannot lock the car or start a
 * charge. The same ring can show the remaining climate timer when idle.
 */
@Composable
private fun HoldAction(
    onTrigger: () -> Unit,
    modifier: Modifier = Modifier,
    ring: Boolean = true,
    idleProgress: Float = 0f,
    idleRingColor: Color = Color.Unspecified,
    content: @Composable (Float, Boolean) -> Unit,
) {
    val interaction = remember { MutableInteractionSource() }
    val pressed by interaction.collectIsPressedAsState()
    var progress by remember { mutableFloatStateOf(0f) }
    var fired by remember { mutableStateOf(false) }
    val haptic = LocalHapticFeedback.current
    val ringColor = MaterialTheme.colorScheme.primary

    LaunchedEffect(pressed) {
        if (!pressed) {
            progress = 0f
            fired = false
            return@LaunchedEffect
        }
        haptic.performHapticFeedback(HapticFeedbackType.TextHandleMove)
        val started = System.currentTimeMillis()
        while (true) {
            val p = ((System.currentTimeMillis() - started) / 1500f).coerceIn(0f, 1f)
            progress = p
            if (p >= 1f) {
                if (!fired) {
                    fired = true
                    haptic.performHapticFeedback(HapticFeedbackType.LongPress)
                    onTrigger()
                }
                break
            }
            delay(16)
        }
    }

    val scale by animateFloatAsState(
        targetValue = if (pressed) 1.1f else 1f,
        animationSpec = spring(stiffness = Spring.StiffnessMediumLow),
        label = "holdScale",
    )
    val shownProgress = if (pressed) progress else idleProgress
    // While holding, the ring is the hold progress in the theme primary; when
    // idle it shows the climate timer, optionally in a warning color when the
    // run is almost over.
    val shownColor = if (pressed || idleRingColor == Color.Unspecified) {
        ringColor
    } else {
        idleRingColor
    }
    Box(
        modifier
            .graphicsLayer {
                scaleX = scale
                scaleY = scale
            }
            .drawWithContent {
                drawContent()
                if (ring && shownProgress > 0f) {
                    val stroke = 3.dp.toPx()
                    drawArc(
                        color = shownColor,
                        startAngle = -90f,
                        sweepAngle = 360f * shownProgress.coerceIn(0f, 1f),
                        useCenter = false,
                        style = Stroke(stroke),
                        topLeft = Offset(stroke / 2f, stroke / 2f),
                        size = Size(size.width - stroke, size.height - stroke),
                    )
                }
            }
            .clickable(
                interactionSource = interaction,
                indication = null,
                onClick = {},
            )
    ) {
        content(progress, pressed)
    }
}
