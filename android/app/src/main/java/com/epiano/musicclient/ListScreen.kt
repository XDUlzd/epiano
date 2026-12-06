package com.epiano.musicclient

import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.OutlinedTextFieldDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp

@Composable
fun ListScreen(onOpenPlayer: () -> Unit, onOpenSetup: () -> Unit) {
    var searchQ by remember { mutableStateOf("") }
    val listState = rememberLazyListState()

    Column(modifier = Modifier
        .fillMaxSize()
        .background(AppColors.Bg)
        .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp)) {

        Row(modifier = Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
            Text("ePiano 音乐客户端", style = MaterialTheme.typography.headlineSmall,
                 fontWeight = FontWeight.Bold, color = AppColors.Text,
                 modifier = Modifier.weight(1f))
            Text("⚙", style = MaterialTheme.typography.titleMedium, color = AppColors.Sub,
                 modifier = Modifier.clickable { onOpenSetup() }.padding(6.dp))
        }

        OutlinedTextField(
            value = searchQ,
            onValueChange = { searchQ = it },
            label = { Text("搜索歌名或歌手") },
            singleLine = true,
            colors = OutlinedTextFieldDefaults.colors(
                focusedBorderColor = AppColors.Green,
                unfocusedBorderColor = AppColors.Line,
                focusedTextColor = AppColors.Text,
                unfocusedTextColor = AppColors.Text,
                cursorColor = AppColors.Green),
            modifier = Modifier.fillMaxWidth()
        )

        Row(modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically) {
            Text("${PlayerState.songs.size} 首", style = MaterialTheme.typography.bodySmall,
                 color = AppColors.Sub)
            Spacer(Modifier.weight(1f))
            Text(PlayerState.mode.label, style = MaterialTheme.typography.bodySmall,
                 color = AppColors.Green)
        }

        Text(PlayerState.status, style = MaterialTheme.typography.bodySmall,
             color = AppColors.Sub)

        Box(modifier = Modifier
            .fillMaxWidth()
            .weight(1f)
            .background(AppColors.Card, RoundedCornerShape(12.dp))) {
            val visible = if (searchQ.isBlank()) PlayerState.songs
                          else PlayerState.songs.filter {
                              it.title.contains(searchQ, true) ||
                              it.artist.contains(searchQ, true) }

            if (PlayerState.songs.isEmpty()) {
                Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                    Text("歌单为空——点击右上角 ⚙ 配置服务器", color = AppColors.Dim)
                }
            } else if (visible.isEmpty()) {
                Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                    Text("没有匹配的歌曲", color = AppColors.Dim)
                }
            } else {
                LazyColumn(state = listState) {
                    items(visible) { song ->
                        val index = PlayerState.songs.indexOf(song)
                        val active = index == PlayerState.currentIndex
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable {
                                    PlayerState.playAt(index)
                                    onOpenPlayer()
                                }
                                .background(if (active) AppColors.GreenDim else Color.Transparent)
                                .padding(horizontal = 14.dp, vertical = 10.dp)
                        ) {
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                /* 封面缩略：歌名渐变；播放中显示均衡器动画 */
                                Box(modifier = Modifier
                                    .size(44.dp)
                                    .background(artBrush(song.title),
                                                RoundedCornerShape(8.dp)),
                                    contentAlignment = Alignment.Center) {
                                    if (active) {
                                        EqBars()
                                    } else {
                                        Text("${index + 1}", color = Color(0xFF8a9098),
                                             style = MaterialTheme.typography.labelMedium)
                                    }
                                }
                                Spacer(Modifier.width(12.dp))
                                Column(modifier = Modifier.weight(1f)) {
                                    Text(song.title,
                                         style = MaterialTheme.typography.bodyLarge,
                                         fontWeight = if (active) FontWeight.Bold
                                                      else FontWeight.Normal,
                                         color = if (active) AppColors.Green
                                                 else Color(0xFFe6e8ec),
                                         maxLines = 1)
                                    Text(song.artist,
                                         style = MaterialTheme.typography.bodySmall,
                                         color = AppColors.Sub, maxLines = 1)
                                }
                                Text("${song.sizeMb.toInt()} MB",
                                     style = MaterialTheme.typography.labelSmall,
                                     color = AppColors.Dim)
                            }
                        }
                    }
                }
            }
        }
    }
}

/* 播放中的均衡器动画（3 根跳动条） */
@Composable
fun EqBars() {
    val inf = rememberInfiniteTransition(label = "eq")
    val h1 by inf.animateFloat(5f, 16f,
        infiniteRepeatable(tween(480), RepeatMode.Reverse), label = "h1")
    val h2 by inf.animateFloat(16f, 6f,
        infiniteRepeatable(tween(560), RepeatMode.Reverse), label = "h2")
    val h3 by inf.animateFloat(8f, 15f,
        infiniteRepeatable(tween(520), RepeatMode.Reverse), label = "h3")
    Row(verticalAlignment = Alignment.Bottom,
        horizontalArrangement = Arrangement.spacedBy(2.dp),
        modifier = Modifier.height(16.dp)) {
        Box(Modifier.width(3.dp).height(h1.dp).background(AppColors.Green, CircleShape))
        Box(Modifier.width(3.dp).height(h2.dp).background(AppColors.Green, CircleShape))
        Box(Modifier.width(3.dp).height(h3.dp).background(AppColors.Green, CircleShape))
    }
}
