#include "MainWindow.h"

#include <QComboBox>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QStatusBar>
#include <QTabWidget>
#include <QVBoxLayout>

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
{
    buildUi();
}

void MainWindow::buildUi()
{
    setWindowTitle("Automotive Diagnostic Workbench");
    resize(1100, 720);

    auto* central = new QWidget(this);
    auto* mainLayout = new QVBoxLayout(central);

    auto* connectionGroup = new QGroupBox("DoIP Connection", central);
    auto* connectionLayout = new QHBoxLayout(connectionGroup);

    auto* hostEdit = new QLineEdit("192.168.64.128", connectionGroup);
    hostEdit->setMaximumWidth(180);

    auto* portSpinBox = new QSpinBox(connectionGroup);
    portSpinBox->setRange(1, 65535);
    portSpinBox->setValue(13400);

    auto* targetComboBox = new QComboBox(connectionGroup);
    targetComboBox->addItem("ECU-A (0x0001)", 0x0001);
    targetComboBox->addItem("ECU-B (0x0002)", 0x0002);

    auto* connectButton = new QPushButton("Connect", connectionGroup);
    connectButton->setEnabled(false);
    connectButton->setToolTip("DoIP communication will be added in the next stage");

    connectionLayout->addWidget(new QLabel("Host:", connectionGroup));
    connectionLayout->addWidget(hostEdit);
    connectionLayout->addWidget(new QLabel("Port:", connectionGroup));
    connectionLayout->addWidget(portSpinBox);
    connectionLayout->addWidget(new QLabel("Target:", connectionGroup));
    connectionLayout->addWidget(targetComboBox);
    connectionLayout->addWidget(connectButton);
    connectionLayout->addStretch();

    auto* tabs = new QTabWidget(central);

    const auto makePage = [tabs](const QString& text) {
        auto* label = new QLabel(text, tabs);
        label->setAlignment(Qt::AlignCenter);
        return label;
    };

    tabs->addTab(
        makePage("Session, SecurityAccess, DID and DTC operations"),
        "Diagnostics");

    tabs->addTab(
        makePage("Firmware download and resume controls"),
        "Firmware Download");

    tabs->addTab(
        makePage("DoIP / UDS request and response trace"),
        "Packet Trace");

    tabs->addTab(
        makePage("Latency, throughput and resume benchmark results"),
        "Benchmark Results");

    mainLayout->addWidget(connectionGroup);
    mainLayout->addWidget(tabs, 1);

    setCentralWidget(central);
    statusBar()->showMessage("Not connected");
}
